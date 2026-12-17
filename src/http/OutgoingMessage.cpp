#include "native/http/OutgoingMessage.hpp"
#include "native/http/HttpUtils.hpp"
#include "native/http/IncomingMessage.hpp"

#include <cctype>
#include <cstring>

namespace native {
namespace http {

OutgoingMessage::OutgoingMessage()
    : _headerSent(false), _sent(false), _last(false), _chunkedEncoding(false), _shouldKeepAlive(true),
      _skipBody(false), _skipLength(false) {}

OutgoingMessage::OutgoingMessage(const IncomingMessage &incomming)
    : MessageBase(incomming), _headerSent(false), _sent(false), _last(false), _chunkedEncoding(false),
      _shouldKeepAlive(true), _skipBody(false), _skipLength(false) {}

OutgoingMessage::~OutgoingMessage() {}

std::string OutgoingMessage::getMessageHeaderRaw() const {
  std::string message;
  message.reserve(512);
  // first line in the case of request is: 'GET /index.html HTTP/1.1\r\n'
  // in the case of response it is: 'HTTP/1.1 200 OK\r\n'
  setHeaderFirstLine(message);

  for (const auto &h : _headers) {
    message += h.first;
    message += ": ";
    message += h.second;
    message += "\r\n";
  }
  message += "\r\n";

  return message;
}

void OutgoingMessage::prepareHeaders(const std::string &iFirstPart) {
  if (_skipLength) {
    _headers.erase("Content-Length");
    _headers.erase("Transfer-Encoding");
  } else if (_last) {
    // The whole body is known
    if (_headers.find("Content-Length") == _headers.end()) {
      _headers["Content-Length"] = std::to_string(iFirstPart.size());
    }
  } else if (_httpMajor == 1 && _headers.find("Content-Length") == _headers.end()) {
    if (_httpMinor >= 1) {
      _chunkedEncoding = true;
      _headers["Transfer-Encoding"] = "chunked";
    } else {
      // HTTP/1.0 doesn't know chunks, the end of the body is the end of the connection
      _shouldKeepAlive = false;
    }
  }

  if (_httpMajor == 1) {
    _headers["Connection"] = _shouldKeepAlive ? "keep-alive" : "close";
  }
}

Future<void> OutgoingMessage::writeData(const std::string &str) {
  NNATIVE_ASSERT(!_sent);
  std::string data;

  if (!_headerSent) {
    prepareHeaders(str);
    _headerSent = true;
    data = getMessageHeaderRaw();
  }

  if (!_skipBody) {
    if (!_chunkedEncoding) {
      data += str;
    } else if (!str.empty()) {
      // An empty chunk means the end of the body
      std::stringstream size;
      size << std::hex << str.size();
      data += size.str() + "\r\n" + str + "\r\n";
    }
    if (_chunkedEncoding && _last) {
      data += "0\r\n\r\n";
    }
  }

  return sendData(data);
}

Future<void> OutgoingMessage::endData(const std::string &str) {
  NNATIVE_ASSERT(!_last);

  _last = true;
  Future<void> future = writeData(str);
  _sent = true;
  return future;
}

void OutgoingMessage::setHeader(const std::string &key, const std::string &value) {
  // Avoid header injection
  if (key.empty() || value.find_first_of(std::string("\r\n\0", 3)) != std::string::npos) {
    throw Exception("Invalid header " + key);
  }
  for (const unsigned char c : key) {
    if (!std::isalnum(c) && (c == 0 || std::strchr("!#$%&'*+-.^_`|~", c) == nullptr)) {
      throw Exception("Invalid header name");
    }
  }
  _headers[key] = value;
}

bool OutgoingMessage::removeHeader(const std::string &key) { return _headers.erase(key) > 0; }

} /* namespace http */
} /* namespace native */
