#ifndef __NATIVE_HTTP_INCOMINGMESSAGE_HPP__
#define __NATIVE_HTTP_INCOMINGMESSAGE_HPP__

#include "../text.hpp"
#include "MessageBase.hpp"
#include "UrlObject.hpp"

#include <llhttp.h>
#include <map>
#include <memory>

namespace native {
namespace http {

/**
 * Incoming HTTP message, can be request or response
 */
class IncomingMessage : public MessageBase {
  friend class StreamExchange;
  friend class ClientRequest;

protected:
  IncomingMessage() = delete;
  IncomingMessage(const bool iIsRequest);
  virtual void onMessageComplete() = 0;

  /** Parse HTTP/1.x data. It stops at the end of the message.
   * @return number of used bytes
   */
  size_t parse(const char *buf, size_t len);
  size_t parse(const std::string &buf) { return parse(buf.data(), buf.size()); }
  /** End of the input, it completes a message without a length
   * @return true if the message is complete
   */
  bool finish();
  bool hasParserError() const { return _statusOnError != 0; }
  /// HTTP status that corresponds to the parser error
  int getStatusOnError() const { return _statusOnError; }

  // Used by HTTP/2 and HTTP/3, where the framing is done by the session
  /** Add header or pseudo header.
   * @return false if it is not valid or a limit is reached
   */
  bool addHeader(const std::string &iName, const std::string &iValue);
  bool appendBody(const char *buf, size_t len);
  void completeHeaders();
  void completeMessage();
  void setHttpVersion(unsigned short iMajor, unsigned short iMinor);

public:
  virtual ~IncomingMessage();

  void setMaxBodySize(size_t iSize) { _maxBodySize = iSize; }
  bool shouldKeepAlive() const { return _keepAlive; }

  bool isUpgrade() const { return _upgrade; }
  /// HTTP/2 and HTTP/3: the request was an extended CONNECT (RFC 8441, RFC 9220) for the protocol in its Upgrade
  /// header. It is shown as the GET with Upgrade of HTTP/1.1, so that handlers don't see the difference.
  bool isExtendedConnect() const { return _extendedConnect; }
  const UrlObject &url() const { return _url; }
  const std::string &getBody(void) const { return _body; }

  /// Method of the request message
  unsigned short getMethod() const { return _method; }
  std::string getMethodStr() const;

  bool isHeaderComplete() const { return _headerComplete; }
  bool isMessageComplete() const { return _messageComplete; }

#define XX(num, name, desc)                                                                                            \
  bool isMethod##name() const { return _method == num; }
  HTTP_METHOD_MAP(XX)
#undef XX

  /// Status code of the response message
  unsigned int getStatusCode() const { return _statusCode; }

  /**
   * Returns HTTP parser error name
   *
   * @return HTTP parser error name
   */
  std::string getErrorName() const;

  /**
   * Returns HTTP parser error description
   *
   * @return HTTP parser error description
   */
  std::string getErrorDescription() const;

private:
  void initParser();

  const bool _isRequest;
  bool _upgrade;
  bool _extendedConnect = false;
  std::string _protocol; // :protocol of HTTP/2 and HTTP/3
  bool _initiated;
  bool countHeader(size_t iSize);
  unsigned int _method;
  unsigned int _statusCode;
  std::string _responseStatusString;
  UrlObject _url;
  std::string _body;

  llhttp_t _parser;
  llhttp_settings_t _parserSettings;
  std::string _rawUrl;
  std::string _lastHeaderField;
  std::string _lastHeaderValue;
  size_t _headerSize;
  size_t _maxBodySize;
  int _statusOnError;
  bool _headerComplete;
  bool _messageComplete;
  bool _keepAlive;
  bool _ignoreBody = false; // response to HEAD
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_INCOMINGMESSAGE_HPP__ */
