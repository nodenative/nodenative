#include "KdbLink.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace native::engine::kdb {

namespace {

/// The input is read in pieces of at least this
constexpr size_t MinRead = 64 * 1024;
/// The capability that the login asks for: messages of up to 2 GiB, compressed, with timestamps and guids (kdb+ 3.0)
constexpr char Capability = 3;

bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK; }

std::chrono::milliseconds left(std::chrono::steady_clock::time_point deadline) {
  return std::max(std::chrono::milliseconds(0),
                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
}

} // namespace

bool isName(std::string_view name) {
  return !name.empty() && (std::isalpha(static_cast<unsigned char>(name[0])) != 0 || name[0] == '.') &&
         std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) != 0 || c == '_' || c == '.'; });
}

std::string readLogin(const ConfigValue &params) {
  std::string login;
  if (params.has("user")) {
    login = params["user"].asString();
    if (login.empty() || login.find(':') != std::string::npos) {
      throw ConfigError(params["user"].location(), "user: a name, without ':'");
    }
  }
  if (params.has("password")) {
    if (login.empty()) {
      throw ConfigError(params["password"].location(), "password: with a user");
    }
    login += ":" + params["password"].asString();
  }
  return login;
}

Link::Link(const sockaddr_storage &address, std::string login, size_t maxMessage)
    : _io(nullptr), _address(address), _where(netio::describe(address)), _login(std::move(login)),
      _maxMessage(maxMessage), _rareReads(false) {
  _login += Capability;
  _login += '\0';
}

Link::Link(EngineThread &io, const sockaddr_storage &address, std::string login, size_t maxMessage, bool rareReads)
    : _io(&io), _address(address), _where(netio::describe(address)), _login(std::move(login)), _maxMessage(maxMessage),
      _rareReads(rareReads) {
  _login += Capability;
  _login += '\0';
}

void Link::throwNow(const std::string &why) {
  close();
  throw std::runtime_error("kdb+ " + _where + ": " + why);
}

void Link::connectNow(std::chrono::milliseconds timeout) {
  close();
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  try {
    _socket = netio::tcpConnect(_address, _buffers);
  } catch (const std::runtime_error &e) {
    throwNow(e.what());
  }
  if (!netio::waitReady(_socket, true, left(deadline))) {
    throwNow("no connection after " + std::to_string(timeout.count()) + " ms");
  }
  if (const int result = netio::connectResult(_socket); result != 0) {
    throwNow(netio::errorText(result));
  }
  startLogin();
  while (_state == State::LoggingIn) {
    const bool writing = _loginSent < _login.size();
    if (!netio::waitReady(_socket, writing, left(deadline))) {
      throwNow("no answer to the login after " + std::to_string(timeout.count()) + " ms");
    }
    step();
  }
  if (_state != State::Ready) {
    throwNow(_error);
  }
}

Object
Link::queryNow(std::string_view message, std::chrono::milliseconds timeout, std::shared_ptr<const std::string> *keep) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  _out.append(message);
  for (;;) {
    for (std::span<const std::byte> got = nextMessage(); !got.empty(); got = nextMessage()) {
      if (readHeader(got).type != MessageType::Response) {
        continue; // q's own messages: not for the query
      }
      Object object;
      try {
        object = readMessage(got);
      } catch (const std::runtime_error &e) {
        throwNow(e.what());
      }
      if (object.type() == Type::Error) {
        throw std::runtime_error("kdb+ " + _where + ": '" + std::string(object.text()));
      }
      if (keep != nullptr) {
        // The string that holds it leaves the link, which reads the next ones into another
        const bool uncompressed = got.data() == reinterpret_cast<const std::byte *>(_uncompressed.data());
        std::string &holder = uncompressed ? _uncompressed : _in;
        const size_t offset = size_t(reinterpret_cast<const char *>(got.data()) - holder.data());
        auto kept = std::make_shared<std::string>(std::move(holder));
        holder.clear();
        if (!uncompressed) {
          _inStart = _inEnd = 0;
        }
        if (kept->data() + offset != reinterpret_cast<const char *>(got.data())) { // a short string moves its bytes
          object = readMessage({reinterpret_cast<const std::byte *>(kept->data()) + offset, got.size()});
        }
        *keep = std::move(kept);
      }
      return object;
    }
    if (_state != State::Ready) {
      throwNow(_error);
    }
    if (!netio::waitReady(_socket, !flushed(), left(deadline))) {
      throwNow("no response after " + std::to_string(timeout.count()) + " ms");
    }
    _readable = true;
    step();
  }
}

void Link::goOn() { watch(writing()); }

void Link::connect(std::chrono::milliseconds timeout) {
  close();
  _deadline = std::chrono::steady_clock::now() + timeout;
  try {
    _socket = netio::tcpConnect(_address, _buffers);
  } catch (const std::runtime_error &e) {
    fail(e.what());
    return;
  }
  _state = State::Connecting;
  watch(true);
}

void Link::startLogin() {
  _state = State::LoggingIn;
  _loginSent = 0;
}

void Link::watch(bool writable) {
  if (!_socket) {
    return;
  }
  if (_io == nullptr) {
    return; // the checks only
  }
  if (_rareReads && !_watched) {
    _io->onReadable(_socket.fd(), [this] { _readable = true; }); // the pollers run next
  }
  _io->watch(_socket.fd(), !_rareReads, writable);
  _watched = true;
  _writable = writable;
}

bool Link::step() {
  switch (_state) {
  case State::Closed:
  case State::Failed:
    return false;
  case State::Connecting: {
    const int result = netio::connectResult(_socket);
    if (result == EINPROGRESS) {
      if (std::chrono::steady_clock::now() >= _deadline) {
        fail("no connection in time");
        return true;
      }
      return false;
    }
    if (result != 0) {
      fail(netio::errorText(result));
      return true;
    }
    startLogin();
    [[fallthrough]];
  }
  case State::LoggingIn: {
    bool did = sendLogin();
    if (_state == State::LoggingIn) {
      did = receive() || did;
    }
    if (_state == State::LoggingIn && _inEnd > _inStart) {
      _capability = uint8_t(_in[_inStart++]); // the answer: one byte
      _state = State::Ready;
      did = true;
    } else if (_state == State::LoggingIn && std::chrono::steady_clock::now() >= _deadline &&
               _deadline != std::chrono::steady_clock::time_point{}) {
      fail("no answer to the login in time");
      return true;
    }
    if (_state != State::Ready) {
      if (_watched && _writable != (_loginSent < _login.size())) {
        watch(_loginSent < _login.size());
      }
      return did;
    }
    break;
  }
  case State::Ready:
    break;
  }
  bool did = flush();
  if (_state == State::Ready && (_readable || !_rareReads)) {
    _readable = false;
    did = receive() || did;
  }
  if (_state == State::Ready && _watched && _writable != writing()) {
    watch(writing());
  }
  return did;
}

uint64_t Link::sendParts(std::span<const netio::iovec> parts, uint64_t from, uint64_t total) {
  if (_state != State::Ready || !flushed()) {
    return 0;
  }
  uint64_t at = from;
  while (at < total) {
    size_t first = 0; // the part of `at`, and its bytes sent
    uint64_t skip = at;
    while (first < parts.size() && skip >= parts[first].iov_len) {
      skip -= parts[first].iov_len;
      ++first;
    }
    if (first == parts.size()) {
      break;
    }
    netio::iovec window[64];
    size_t count = 0;
    for (size_t i = first; i < parts.size() && count < std::size(window); ++i) {
      window[count++] = parts[i];
    }
    window[0].iov_base = static_cast<char *>(window[0].iov_base) + skip;
    window[0].iov_len -= skip;
    const ssize_t sent = netio::sendParts(_socket, {window, count});
    if (sent < 0) {
      fail(netio::errorText(errno));
      break;
    }
    if (sent == 0) {
      break;
    }
    at += uint64_t(sent);
  }
  _partsWait = _state == State::Ready && at < total;
  if (_watched && _writable != writing()) {
    watch(writing());
  }
  return at - from;
}

bool Link::sendLogin() {
  bool did = false;
  while (_loginSent < _login.size()) {
    const ssize_t sent = netio::sendSome(_socket, _login.data() + _loginSent, _login.size() - _loginSent);
    if (sent < 0) {
      fail(netio::errorText(errno));
      return true;
    }
    if (sent == 0) {
      break;
    }
    _loginSent += size_t(sent);
    did = true;
  }
  return did;
}

bool Link::flush() {
  bool did = false;
  while (_sent < _out.size()) {
    const ssize_t sent = netio::sendSome(_socket, _out.data() + _sent, _out.size() - _sent);
    if (sent < 0) {
      fail(netio::errorText(errno));
      return true;
    }
    if (sent == 0) {
      break;
    }
    _sent += size_t(sent);
    did = true;
  }
  if (_sent == _out.size() && _sent != 0) {
    _out.clear(); // its memory stays, for the next messages
    _sent = 0;
  }
  return did;
}

bool Link::receive() {
  bool did = false;
  for (;;) {
    if (_in.size() - _inEnd < MinRead) {
      if (_inStart != 0) { // what was read goes first
        std::memmove(_in.data(), _in.data() + _inStart, _inEnd - _inStart);
        _inEnd -= _inStart;
        _inStart = 0;
      }
      if (_in.size() - _inEnd < MinRead) {
        _in.resize(std::max(_in.size() * 2, _inEnd + MinRead));
      }
    }
    const ssize_t got = netio::receiveSome(_socket, _in.data() + _inEnd, _in.size() - _inEnd);
    if (got > 0) {
      _inEnd += size_t(got);
      did = true;
      continue;
    }
    if (got == 0) {
      fail(_state == State::LoggingIn ? "q closed the connection at the login: a wrong user or password?"
                                      : "q closed the connection");
      return true;
    }
    if (!wouldBlock()) {
      fail(netio::errorText(errno));
      return true;
    }
    return did;
  }
}

std::span<const std::byte> Link::nextMessage() {
  if (_state != State::Ready) {
    return {};
  }
  const size_t available = _inEnd - _inStart;
  if (available < HeaderSize) {
    if (available == 0) {
      _inStart = _inEnd = 0;
    }
    return {};
  }
  const auto *at = reinterpret_cast<const std::byte *>(_in.data() + _inStart);
  Header header;
  try {
    header = readHeader({at, HeaderSize});
  } catch (const std::runtime_error &e) {
    fail(e.what());
    return {};
  }
  if (header.size > _maxMessage) { // compressed, it is smaller than what it gives
    fail("a message of " + std::to_string(header.size) + " bytes, above the most taken (" +
         std::to_string(_maxMessage) + ")");
    return {};
  }
  if (available < header.size) {
    if (_in.size() - _inStart < header.size) { // room for all of it: receive() reads into the rest
      std::memmove(_in.data(), _in.data() + _inStart, available);
      _inStart = 0;
      _inEnd = available;
      _in.resize(std::max<size_t>(_in.size(), header.size + MinRead));
    }
    return {};
  }
  _inStart += header.size;
  const std::span<const std::byte> message(at, header.size);
  if (!header.compressed) {
    return message;
  }
  try {
    uncompress(message, _uncompressed, _maxMessage);
  } catch (const std::runtime_error &e) {
    fail(e.what());
    return {};
  }
  return {reinterpret_cast<const std::byte *>(_uncompressed.data()), _uncompressed.size()};
}

void Link::fail(std::string why) {
  _state = State::Failed;
  _error = std::move(why);
}

void Link::close() {
  if (_watched) {
    _io->unwatch(_socket.fd());
    _watched = false;
  }
  _socket.close();
  _state = State::Closed;
  _writable = false;
  _readable = true;
  _deadline = {};
  _loginSent = 0;
  _out.clear();
  _sent = 0;
  _partsWait = false;
  _inStart = _inEnd = 0;
}

} // namespace native::engine::kdb
