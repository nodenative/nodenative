#ifndef __NATIVE_SRC_HTTP_STREAMEXCHANGE_HPP__
#define __NATIVE_SRC_HTTP_STREAMEXCHANGE_HPP__

#include "native/async/Promise.hpp"
#include "native/http/ClientResponse.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerConnection.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"

#include <deque>
#include <optional>

namespace native {
namespace http {

class StreamExchange;

typedef std::vector<std::pair<std::string, std::string>> HeaderList;

/// Request sent by a client over HTTP/2 or HTTP/3
struct StreamRequest {
  HeaderList headers; // with pseudo headers
  std::string body;
  std::shared_ptr<ClientResponse> response;
  /// The request goes on after its headers (an extended CONNECT): the response's headers resolve getResponse(), and
  /// what follows goes to setDataSink(); write() sends more of the request
  bool open = false;
};

/** Connection that multiplexes many streams, HTTP/2 or HTTP/3.
 */
class StreamSession {
public:
  virtual ~StreamSession() {}
  virtual void submitResponse(StreamExchange &iExchange, const HeaderList &iHeaders, const bool iHasBody) = 0;
  /// There is more data to send
  virtual void resume(StreamExchange &iExchange) = 0;
  virtual void resetStream(StreamExchange &iExchange) = 0;
  /// TLS: the verified certificate of the peer, nullptr without one
  virtual std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const { return {}; }
};

/** Connects a HTTP/2 or HTTP/3 stream with the request and response classes.
 */
class StreamExchange : public ServerStream {
public:
  /// Server side, a new request is received
  static std::shared_ptr<StreamExchange> CreateServer(std::shared_ptr<Server> iServer,
                                                      std::weak_ptr<StreamSession> iSession,
                                                      const int64_t iId,
                                                      const unsigned short iHttpMajor);
  /// Client side, the request is sent
  static std::shared_ptr<StreamExchange> CreateClient(std::shared_ptr<Loop> iLoop,
                                                      std::weak_ptr<StreamSession> iSession,
                                                      const StreamRequest &iRequest,
                                                      const unsigned short iHttpMajor);

  int64_t getId() const { return _id; }
  void setId(const int64_t iId) { _id = iId; }
  Future<std::shared_ptr<ClientResponse>> getResponse() { return _responsePromise->getFuture(); }

  /// The server guarantees that the request was not processed
  bool isRefused() const { return _refused; }
  void setRefused() { _refused = true; }

  /// The request is not complete yet, so limit the time for it
  void startTimeout();

  /// Client side: give up the request, the other ones from the same connection are not affected
  void cancel(const FutureError &iError);
  /// Client side, an open request: what the server sends after the response's headers, and its end (or the stream's)
  void setDataSink(std::function<void(const char *, size_t)> iData, std::function<void()> iEnd);
  /// Client side, an open request: more of the request; iLast ends it. Resolved when the transport took it.
  Future<void> write(std::string iData, bool iLast);

  // Events from the session
  void onHeader(const std::string &iName, const std::string &iValue);
  void onHeadersComplete();
  void onBody(const char *buf, size_t len);
  void onComplete();
  /// The stream doesn't exist anymore, nothing happens if it was already complete
  void onClosed(const FutureError &iError);

  // Outgoing data
  bool hasData() const { return !_out.empty(); }
  bool isLast() const { return _last; }
  /// Copy data for transport
  size_t read(uint8_t *buf, const size_t len);
  /// Get data for transport that needs it until it is acknowledged
  const std::string &retain();
  void acknowledge(size_t iSize);

  // ServerStream
  Future<void> send(const int iStatus, const Headers *iHeaders, const std::string &iBody, const bool iLast) override;
  void reset() override;
  std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const override {
    std::shared_ptr<StreamSession> session = _session.lock();
    return session ? session->getPeerCertificate() : nullptr;
  }

private:
  StreamExchange(std::shared_ptr<Loop> iLoop, std::weak_ptr<StreamSession> iSession, const int64_t iId);
  IncomingMessage *getMessage();
  void resolveSent();

  std::shared_ptr<Loop> _loop;
  std::weak_ptr<StreamSession> _session;
  int64_t _id;
  std::shared_ptr<ServerConnection> _connection;
  std::shared_ptr<ClientResponse> _response;
  std::optional<Promise<std::shared_ptr<ClientResponse>>> _responsePromise;
  bool _failed;
  bool _refused = false;
  bool _complete;
  bool _extended = false; // server: an extended CONNECT, processed when its headers came
  bool _open = false;     // client: an open request
  bool _answered = false; // client: the response of an open request came
  std::string _early;     // client: data of an open request before setDataSink()
  bool _ended = false;    // client: the server ended the stream of an open request
  std::function<void(const char *, size_t)> _sinkData;
  std::function<void()> _sinkEnd;

  std::string _out;
  size_t _outOffset;
  bool _last;
  std::deque<std::string> _retained;
  size_t _retainedAcknowledged;
  std::vector<Promise<void>> _sentPromises;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP_STREAMEXCHANGE_HPP__ */
