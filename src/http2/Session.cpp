#include "Session.hpp"

#include <nghttp2/nghttp2.h>

namespace native {
namespace http2 {

namespace {

const size_t MaxPendingWrite = 256 * 1024;
const uint32_t MaxStreams = 100;
const int32_t StreamWindow = 1024 * 1024;
const int32_t ConnectionWindow = 4 * 1024 * 1024;

std::vector<nghttp2_nv> toNv(const http::HeaderList &iHeaders) {
  std::vector<nghttp2_nv> result;
  result.reserve(iHeaders.size());
  for (const auto &header : iHeaders) {
    result.push_back({reinterpret_cast<uint8_t *>(const_cast<char *>(header.first.data())),
                      reinterpret_cast<uint8_t *>(const_cast<char *>(header.second.data())), header.first.size(),
                      header.second.size(), NGHTTP2_NV_FLAG_NONE});
  }
  return result;
}

} /* namespace */

struct Session::Callbacks {
  static Session &self(void *iData) { return *static_cast<Session *>(iData); }

  static http::StreamExchange *find(void *iData, const int32_t iId) {
    auto it = self(iData)._streams.find(iId);
    return it == self(iData)._streams.end() ? nullptr : it->second.get();
  }

  static int onBeginHeaders(nghttp2_session *, const nghttp2_frame *frame, void *data) {
    Session &session = self(data);
    if (session._server && !session._closed && frame->hd.type == NGHTTP2_HEADERS && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
      const int32_t id = frame->hd.stream_id;
      session._streams[id] =
          http::StreamExchange::CreateServer(session._server, std::weak_ptr<Session>(session.shared_from_this()), id, 2);
      session._newStreams.push_back(session._streams[id]);
    }
    return 0;
  }

  static int onHeader(nghttp2_session *,
                      const nghttp2_frame *frame,
                      const uint8_t *name,
                      size_t namelen,
                      const uint8_t *value,
                      size_t valuelen,
                      uint8_t,
                      void *data) {
    if (http::StreamExchange *stream = find(data, frame->hd.stream_id)) {
      stream->onHeader(std::string(reinterpret_cast<const char *>(name), namelen),
                       std::string(reinterpret_cast<const char *>(value), valuelen));
    }
    return 0;
  }

  static int onFrame(nghttp2_session *, const nghttp2_frame *frame, void *data) {
    if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA) {
      return 0;
    }
    auto it = self(data)._streams.find(frame->hd.stream_id);
    if (it == self(data)._streams.end()) {
      return 0;
    }
    std::shared_ptr<http::StreamExchange> stream = it->second;
    if (frame->hd.type == NGHTTP2_HEADERS) {
      stream->onHeadersComplete();
    }
    if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
      stream->onComplete();
    }
    return 0;
  }

  static int onDataChunk(nghttp2_session *, uint8_t, int32_t id, const uint8_t *buf, size_t len, void *data) {
    auto it = self(data)._streams.find(id);
    if (it != self(data)._streams.end()) {
      std::shared_ptr<http::StreamExchange> stream = it->second; // it may be reset
      stream->onBody(reinterpret_cast<const char *>(buf), len);
    }
    return 0;
  }

  static int onStreamClose(nghttp2_session *, int32_t id, uint32_t code, void *data) {
    Session &session = self(data);
    auto it = session._streams.find(id);
    if (it != session._streams.end()) {
      std::shared_ptr<http::StreamExchange> stream = it->second;
      session._streams.erase(it);
      if (code == NGHTTP2_REFUSED_STREAM) {
        stream->setRefused();
      }
      if (code == NGHTTP2_NO_ERROR) {
        // Every stream ends so, a constant error avoids building the text each time
        static const FutureError Closed(std::string("HTTP/2 stream closed: ") + nghttp2_http2_strerror(code));
        stream->onClosed(Closed);
      } else {
        stream->onClosed(FutureError(std::string("HTTP/2 stream closed: ") + nghttp2_http2_strerror(code)));
      }
      session._restartIdle = session._streams.empty();
    }
    return 0;
  }

  static nghttp2_ssize
  read(nghttp2_session *, int32_t id, uint8_t *buf, size_t len, uint32_t *flags, nghttp2_data_source *, void *data) {
    http::StreamExchange *stream = find(data, id);
    if (stream == nullptr) {
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    const size_t size = stream->read(buf, len);
    if (!stream->hasData()) {
      if (stream->isLast()) {
        *flags |= NGHTTP2_DATA_FLAG_EOF;
      } else if (size == 0) {
        return NGHTTP2_ERR_DEFERRED;
      }
    }
    return static_cast<nghttp2_ssize>(size);
  }
};

Session::Session(std::shared_ptr<net::Socket> iSocket, std::shared_ptr<http::Server> iServer, std::shared_ptr<Loop> iLoop)
    : _socket(iSocket), _server(iServer), _loop(iLoop), _session(nullptr), _pendingWrite(0), _busy(false),
      _closed(false) {
  nghttp2_session_callbacks *callbacks;
  nghttp2_session_callbacks_new(&callbacks);
  nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, Callbacks::onBeginHeaders);
  nghttp2_session_callbacks_set_on_header_callback(callbacks, Callbacks::onHeader);
  nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, Callbacks::onFrame);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, Callbacks::onDataChunk);
  nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, Callbacks::onStreamClose);
  const int result = _server ? nghttp2_session_server_new(&_session, callbacks, this)
                             : nghttp2_session_client_new(&_session, callbacks, this);
  nghttp2_session_callbacks_del(callbacks);
  if (result != 0) {
    throw Exception(std::string("nghttp2 session: ") + nghttp2_strerror(result));
  }
}

Session::~Session() { nghttp2_session_del(_session); }

std::shared_ptr<Session> Session::CreateServer(std::shared_ptr<net::Socket> iSocket,
                                               std::shared_ptr<http::Server> iServer) {
  return std::shared_ptr<Session>(new Session(iSocket, iServer, iServer->getLoop()));
}

std::shared_ptr<Session> Session::CreateClient(std::shared_ptr<net::Socket> iSocket, std::shared_ptr<Loop> iLoop) {
  return std::shared_ptr<Session>(new Session(iSocket, {}, iLoop));
}

void Session::start(const std::string &iData) {
  _self = shared_from_this();
  std::weak_ptr<Session> sessionWeak = _self;
  _socket->setDataCallback([sessionWeak](const char *buf, ssize_t len) {
    if (std::shared_ptr<Session> session = sessionWeak.lock()) {
      session->onData(buf, len);
    }
  });

  std::vector<nghttp2_settings_entry> settings = {{NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, StreamWindow}};
  if (_server) {
    settings.push_back({NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, MaxStreams});
    settings.push_back({NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, 1}); // WebSocket, RFC 8441
    _server->addSession(_self);
    restartIdleTimer();
  } else {
    settings.push_back({NGHTTP2_SETTINGS_ENABLE_PUSH, 0});
  }
  nghttp2_submit_settings(_session, NGHTTP2_FLAG_NONE, settings.data(), settings.size());
  nghttp2_session_set_local_window_size(_session, NGHTTP2_FLAG_NONE, 0, ConnectionWindow);

  if (!iData.empty()) {
    onData(iData.data(), iData.size());
  } else {
    flush();
  }
}

void Session::restartIdleTimer() {
  if (!_server || _closed) {
    return;
  }
  if (!_idleTimer) {
    std::weak_ptr<Session> sessionWeak = shared_from_this();
    _idleTimer = Timer::Create(_loop, [sessionWeak]() {
      std::shared_ptr<Session> session = sessionWeak.lock();
      // An active stream has its own timeout
      if (session && session->_streams.empty()) {
        session->close();
      }
    });
  }
  const uint64_t timeout = _server->getIdleConnectionTimeoutSeconds() * 1000;
  _idleTimer->start(timeout, timeout);
}

void Session::onData(const char *buf, ssize_t len) {
  if (_closed) {
    return;
  }
  if (len < 0) {
    shutdown(FutureError(static_cast<int>(len), "HTTP/2 connection"));
    return;
  }
  std::shared_ptr<Session> instance = shared_from_this();
  _busy = true;
  const nghttp2_ssize result =
      nghttp2_session_mem_recv2(_session, reinterpret_cast<const uint8_t *>(buf), static_cast<size_t>(len));
  _busy = false;
  for (const std::weak_ptr<http::StreamExchange> &streamWeak : _newStreams) {
    if (std::shared_ptr<http::StreamExchange> stream = streamWeak.lock()) {
      stream->startTimeout();
    }
  }
  _newStreams.clear();
  if (result < 0) {
    nghttp2_session_terminate_session(_session, NGHTTP2_PROTOCOL_ERROR);
    flush();
    shutdown(FutureError(std::string("HTTP/2 protocol error: ") + nghttp2_strerror(static_cast<int>(result))));
    return;
  }
  flush();
}

void Session::flush() {
  if (_busy || _closed) {
    return;
  }

  std::shared_ptr<Session> instance = shared_from_this();
  while (_pendingWrite < MaxPendingWrite) {
    std::string out;
    bool failed = false;
    _busy = true;
    while (out.size() < 64 * 1024) {
      const uint8_t *data;
      const nghttp2_ssize size = nghttp2_session_mem_send2(_session, &data);
      if (size <= 0) {
        failed = size < 0;
        break;
      }
      out.append(reinterpret_cast<const char *>(data), static_cast<size_t>(size));
    }
    _busy = false;

    if (failed) {
      shutdown(FutureError("HTTP/2 send error"));
      return;
    }
    if (out.empty()) {
      break;
    }
    const size_t size = out.size();
    Future<void> written = _socket->write(std::move(out));
    const std::shared_ptr<FutureShared<void>> shared = written.getFutureShared();
    if (shared->isReady() && shared->getError() == nullptr) {
      continue;
    }
    _pendingWrite += size;
    written
        .then([instance, size]() {
          instance->_pendingWrite -= size;
          instance->flush();
        })
        .error([instance](const FutureError &err) { instance->shutdown(err); });
  }

  if (_restartIdle) {
    _restartIdle = false;
    restartIdleTimer();
  }
  if (_pendingWrite == 0 && !nghttp2_session_want_read(_session) && !nghttp2_session_want_write(_session)) {
    shutdown(FutureError(UV_EOF, "HTTP/2 connection"));
  }
}

void Session::close() {
  if (_closed) {
    return;
  }
  nghttp2_session_terminate_session(_session, NGHTTP2_NO_ERROR);
  flush();
  shutdown(FutureError(UV_ECANCELED, "HTTP/2 connection"));
}

void Session::shutdown(const FutureError &iError) {
  if (_closed) {
    return;
  }
  _closed = true;
  std::shared_ptr<Session> instance = std::move(_self);
  _self.reset();
  if (_idleTimer) {
    _idleTimer->close();
    _idleTimer.reset();
  }
  std::map<int64_t, std::shared_ptr<http::StreamExchange>> streams;
  streams.swap(_streams);
  for (auto &stream : streams) {
    stream.second->onClosed(iError);
  }
  _socket->close();
  if (_server) {
    _server->removeSession(instance);
  }
}

bool Session::isOpen() const { return !_closed && nghttp2_session_check_request_allowed(_session) != 0; }

std::shared_ptr<http::StreamExchange> Session::request(const http::StreamRequest &iRequest) {
  std::shared_ptr<http::StreamExchange> stream =
      http::StreamExchange::CreateClient(_loop, std::weak_ptr<Session>(shared_from_this()), iRequest, 2);
  const std::vector<nghttp2_nv> headers = toNv(iRequest.headers);
  nghttp2_data_provider2 provider = {};
  provider.read_callback = Callbacks::read;
  const int32_t id = nghttp2_submit_request2(_session, nullptr, headers.data(), headers.size(),
                                             iRequest.body.empty() && !iRequest.open ? nullptr : &provider, nullptr);
  if (_closed || id < 0) {
    stream->onClosed(FutureError(_closed ? "HTTP/2 connection is closed" : nghttp2_strerror(id)));
  } else {
    stream->setId(id);
    _streams[id] = stream;
    flush();
  }
  return stream;
}

void Session::submitResponse(http::StreamExchange &iExchange, const http::HeaderList &iHeaders, const bool iHasBody) {
  const std::vector<nghttp2_nv> headers = toNv(iHeaders);
  nghttp2_data_provider2 provider = {};
  provider.read_callback = Callbacks::read;
  nghttp2_submit_response2(_session, static_cast<int32_t>(iExchange.getId()), headers.data(), headers.size(),
                           iHasBody ? &provider : nullptr);
  flush();
}

void Session::resume(http::StreamExchange &iExchange) {
  nghttp2_session_resume_data(_session, static_cast<int32_t>(iExchange.getId()));
  flush();
}

void Session::resetStream(http::StreamExchange &iExchange) {
  nghttp2_submit_rst_stream(_session, NGHTTP2_FLAG_NONE, static_cast<int32_t>(iExchange.getId()), NGHTTP2_CANCEL);
  if (!_server) {
    // nghttp2 doesn't report the end of a request that was still in its queue
    auto it = _streams.find(iExchange.getId());
    if (it != _streams.end()) {
      std::shared_ptr<http::StreamExchange> stream = it->second;
      _streams.erase(it);
      stream->onClosed(FutureError(UV_ECANCELED, "HTTP/2 stream"));
    }
  }
  flush();
}

} /* namespace http2 */
} /* namespace native */
