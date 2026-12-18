#ifndef __NATIVE_HTTP_OUTGOINGMESSAGE_HPP__
#define __NATIVE_HTTP_OUTGOINGMESSAGE_HPP__

#include "../async.hpp"
#include "../text.hpp"
#include "MessageBase.hpp"

#include <memory>
#include <sstream>
#include <string>

namespace native {

namespace http {

class IncomingMessage;

class OutgoingMessage : public MessageBase {
protected:
  OutgoingMessage();
  OutgoingMessage(const IncomingMessage &incomming);
  virtual void setHeaderFirstLine(std::string &ioMessageRaw) const = 0;
  virtual Future<void> sendData(const std::string &data) = 0;

  /// Send a part of the body, the headers are sent before the first one
  virtual Future<void> writeData(const std::string &str);
  /// Send the last part of the body
  virtual Future<void> endData(const std::string &body);

  /// Select how the body is delimited. It is called before the headers are sent
  void prepareHeaders(const std::string &iFirstPart);

public:
  virtual ~OutgoingMessage();

  /** Set header value. Throws an Exception if it contains characters that are not allowed, e.g. new line.
   */
  void setHeader(const std::string &key, const std::string &value);
  bool removeHeader(const std::string &key);

  std::string getMessageHeaderRaw() const;

  /// The whole message was sent
  bool isSent() const { return _sent; }
  bool isHeaderSent() const { return _headerSent; }

protected:
  bool _headerSent;
  bool _sent;
  bool _last;
  bool _chunkedEncoding;
  bool _shouldKeepAlive;
  /// The message cannot have a body, e.g. response to HEAD
  bool _skipBody;
  /// The message cannot have even a content length, e.g. status 204
  bool _skipLength;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_OUTGOINGMESSAGE_HPP__ */
