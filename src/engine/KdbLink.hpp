#pragma once

// A connection to a q process for the kdb nodes (KdbNodes.hpp). Internal: not installed with the headers.

#include "KdbIpc.hpp"
#include "NetIo.hpp"
#include "native/engine/EngineThread.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace native::engine::kdb {

/// A name of q, of a table or a function: letters, digits, _ and dots, from a letter or a dot
bool isName(std::string_view name);
/// The login of the params user and password: "user:password", "user", or empty. Throws ConfigError.
std::string readLogin(const ConfigValue &params);

/// A connection to q on the thread of a node, which it never blocks once the engine runs: a non-blocking socket,
/// watched by the thread (libuv mode) or read in each round (busy mode). It logs in with q's handshake, sends the
/// messages of output() in their order, then those of sendParts(), and frames those that q sends (nextMessage()).
class Link {
public:
  enum class State { Closed, Connecting, LoggingIn, Ready, Failed };

  /// login: "user:password", "user", or empty. maxMessage: the largest message that q may send, uncompressed; a larger
  /// one fails the connection. rareReads: q sends little once logged in (answers, the end of the connection), and the
  /// socket is read only when it is readable (EngineThread::onReadable(): every millisecond on a busy thread), not in
  /// every step.
  Link(EngineThread &io, const sockaddr_storage &address, std::string login, size_t maxMessage, bool rareReads = false);
  /// A link without a thread, for connectNow() and queryNow() only: a table read at the load
  Link(const sockaddr_storage &address, std::string login, size_t maxMessage);
  ~Link() { close(); }
  Link(const Link &) = delete;
  Link &operator=(const Link &) = delete;

  /// "127.0.0.1:5010"
  const std::string &where() const { return _where; }
  /// The system's buffers of the next connections (SO_SNDBUF, SO_RCVBUF), 0 for the default
  void setBuffers(netio::Buffers buffers) { _buffers = buffers; }

  /// Connects and logs in, waiting at most timeout: for the checks before the start, on the node's thread. Throws
  /// std::runtime_error "kdb+ host:port: why".
  void connectNow(std::chrono::milliseconds timeout);
  /// On a connection of connectNow(): sends a sync message (with its header) and waits at most timeout for its
  /// response, which it returns, valid until the next call of the link. With keep, the response is in *keep instead,
  /// which the link lets go: valid while it is kept, and what q sent after it is lost. Throws std::runtime_error with
  /// q's error.
  Object queryNow(std::string_view message,
                  std::chrono::milliseconds timeout,
                  std::shared_ptr<const std::string> *keep = nullptr);
  /// After the checks: the thread watches the socket
  void goOn();

  /// Starts connecting without waiting: step() goes on, and fails the connection if it isn't Ready after timeout
  void connect(std::chrono::milliseconds timeout);
  /// In a poller of the thread: advances the connection and the login, sends output(), reads what q sent. True if it
  /// did something. Then state() may be Failed, and error() says why.
  bool step();

  /// The messages to send, whole, appended at its end (a Writer): step() sends them in their order
  std::string &output() { return _out; }
  /// All of output() is sent
  bool flushed() const { return _sent == _out.size(); }
  /// Once output() is sent, in Ready: sends the bytes of parts from `from` (total: the bytes of all the parts) as far
  /// as the socket takes them now, and returns how many it sent. While some wait, the thread watches the socket for
  /// writes: call it again then. An error fails the connection.
  uint64_t sendParts(std::span<const netio::iovec> parts, uint64_t from, uint64_t total);
  /// The next message that q sent, uncompressed, its header included; empty if none came whole. Valid until the next
  /// call of the link. A message that isn't q's fails the connection.
  std::span<const std::byte> nextMessage();

  /// Fails the connection: Failed, with why
  void fail(std::string why);
  /// Unwatches its socket and closes it, without output(): Closed
  void close();

  State state() const { return _state; }
  const std::string &error() const { return _error; }
  /// The capability that q gave at the login: 3 since kdb+ 3.0
  uint8_t capability() const { return _capability; }

private:
  void startLogin();
  /// Sends what the login or output() has. False on an error: Failed.
  bool sendLogin();
  bool flush();
  /// Reads what the socket has into the input: true if it read something. On the end of the stream or an error:
  /// Failed.
  bool receive();
  void watch(bool writable);
  /// Writes wait: output(), or the parts of sendParts()
  bool writing() const { return _sent != _out.size() || _partsWait; }
  [[noreturn]] void throwNow(const std::string &why);

  EngineThread *_io; // none for the checks only
  sockaddr_storage _address;
  netio::Buffers _buffers;
  std::string _where;
  std::string _login; // "user:password\3\0"
  size_t _maxMessage;
  bool _rareReads;
  bool _readable = true; // with rareReads: the socket may have something
  netio::Socket _socket;
  bool _watched = false;
  bool _writable = false; // watched for writes
  State _state = State::Closed;
  std::string _error;
  std::chrono::steady_clock::time_point _deadline{}; // of connect()
  uint8_t _capability = 0;
  size_t _loginSent = 0;

  std::string _out; // whole messages, from the first one not sent whole
  size_t _sent = 0;
  bool _partsWait = false; // sendParts() sent some of its bytes only
  std::string _in;         // what came, from _inStart to _inEnd
  size_t _inStart = 0;     // the next message
  size_t _inEnd = 0;
  std::string _uncompressed; // the last message given, when it came compressed
};

} // namespace native::engine::kdb
