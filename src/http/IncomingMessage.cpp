#include "native/http/IncomingMessage.hpp"
#include "native/http/HttpUtils.hpp"

namespace native {
namespace http {

namespace {

const size_t MaxHeaderSize = 80 * 1024;
const size_t DefaultMaxBodySize = 64 * 1024 * 1024;

IncomingMessage *self(llhttp_t *parser) { return static_cast<IncomingMessage *>(parser->data); }

} /* namespace */

IncomingMessage::IncomingMessage(const bool iIsRequest)
    : _isRequest(iIsRequest), _upgrade(false), _initiated(false), _method(0), _statusCode(0), _parser(),
      _parserSettings(), _headerSize(0), _maxBodySize(DefaultMaxBodySize), _statusOnError(0), _headerComplete(false),
      _messageComplete(false), _keepAlive(false) {}

IncomingMessage::~IncomingMessage() {}

std::string IncomingMessage::getMethodStr() const {
  return _isRequest && _headerComplete ? llhttp_method_name(static_cast<llhttp_method_t>(_method)) : "";
}

bool IncomingMessage::countHeader(size_t iSize) {
  _headerSize += iSize;
  if (_headerSize > MaxHeaderSize) {
    _statusOnError = 431;
    return false;
  }
  return true;
}

void IncomingMessage::initParser() {
  NNATIVE_FCALL();

  if (_initiated) {
    return;
  }

  _initiated = true;
  llhttp_settings_init(&_parserSettings);

  _parserSettings.on_url = [](llhttp_t *parser, const char *at, size_t len) -> int {
    // It can be called many times for one URL
    self(parser)->_rawUrl.append(at, len);
    return self(parser)->countHeader(len) ? 0 : -1;
  };
  _parserSettings.on_url_complete = [](llhttp_t *parser) -> int {
    try {
      self(parser)->_url.parse(self(parser)->_rawUrl, parser->method == HTTP_CONNECT);
    } catch (const UrlParseException &) {
      return -1;
    }
    return 0;
  };
  _parserSettings.on_status = [](llhttp_t *parser, const char *at, size_t len) -> int {
    self(parser)->_responseStatusString.append(at, len);
    return self(parser)->countHeader(len) ? 0 : -1;
  };
  _parserSettings.on_header_field = [](llhttp_t *parser, const char *at, size_t len) -> int {
    self(parser)->_lastHeaderField.append(at, len);
    return self(parser)->countHeader(len) ? 0 : -1;
  };
  _parserSettings.on_header_value = [](llhttp_t *parser, const char *at, size_t len) -> int {
    self(parser)->_lastHeaderValue.append(at, len);
    return self(parser)->countHeader(len) ? 0 : -1;
  };
  _parserSettings.on_header_value_complete = [](llhttp_t *parser) -> int {
    IncomingMessage *message = self(parser);
    // Trailers come after the headers are complete. They are not merged because of security reasons (RFC 9110, 6.5.1)
    const bool added = message->_headerComplete || message->addHeader(message->_lastHeaderField, message->_lastHeaderValue);
    message->_lastHeaderField.clear();
    message->_lastHeaderValue.clear();
    return added ? 0 : -1;
  };
  _parserSettings.on_headers_complete = [](llhttp_t *parser) -> int {
    IncomingMessage *message = self(parser);
    message->_upgrade = parser->upgrade;
    message->_httpMajor = parser->http_major;
    message->_httpMinor = parser->http_minor;
    if (message->_isRequest) {
      message->_method = parser->method;
    } else {
      message->_statusCode = parser->status_code;
    }
    message->_headerComplete = true;
    return message->_ignoreBody ? 1 : 0; // llhttp knows already about other responses without body
  };
  _parserSettings.on_body = [](llhttp_t *parser, const char *at, size_t len) -> int {
    return self(parser)->appendBody(at, len) ? 0 : -1;
  };
  _parserSettings.on_message_complete = [](llhttp_t *parser) -> int {
    IncomingMessage *message = self(parser);
    if (!message->_isRequest && message->_statusCode / 100 == 1 && message->_statusCode != 101) {
      // Informational response, the final one comes after
      message->_headerComplete = false;
      message->_headers.clear();
      message->_responseStatusString.clear();
      return 0;
    }
    message->_keepAlive = llhttp_should_keep_alive(parser) != 0;
    message->completeMessage();
    // Don't start with the next pipelined message
    return HPE_PAUSED;
  };

  llhttp_init(&_parser, (_isRequest ? HTTP_REQUEST : HTTP_RESPONSE), &_parserSettings);
  _parser.data = this;
}

std::string IncomingMessage::getErrorName() const {
  return llhttp_errno_name(static_cast<llhttp_errno_t>(llhttp_get_errno(&_parser)));
}

std::string IncomingMessage::getErrorDescription() const {
  const char *reason = llhttp_get_error_reason(&_parser);
  return reason == nullptr ? "" : reason;
}

size_t IncomingMessage::parse(const char *buf, size_t len) {
  initParser();
  const llhttp_errno_t result = llhttp_execute(&_parser, buf, len);
  if (result == HPE_OK) {
    return len;
  }
  if (result != HPE_PAUSED && result != HPE_PAUSED_UPGRADE && _statusOnError == 0) {
    _statusOnError = 400;
  }
  const char *position = llhttp_get_error_pos(&_parser);
  return position == nullptr ? len : static_cast<size_t>(position - buf);
}

bool IncomingMessage::finish() {
  initParser();
  if (!_messageComplete) {
    llhttp_finish(&_parser);
  }
  return _messageComplete;
}

bool IncomingMessage::addHeader(const std::string &iName, const std::string &iValue) {
  if (!iName.empty() && iName[0] == ':') {
    if (!countHeader(iName.size() + iValue.size())) {
      return false;
    }
    if (_isRequest && iName == ":method") {
      for (int method = 0; method < HTTP_ALL_METHOD_COUNT; ++method) {
        if (iValue == llhttp_method_name(static_cast<llhttp_method_t>(method))) {
          _method = method;
          return true;
        }
      }
      _statusOnError = 501;
      return false;
    }
    if (_isRequest && iName == ":path") {
      try {
        _url.parse(iValue);
      } catch (const UrlParseException &) {
        _statusOnError = 400;
        return false;
      }
      return true;
    }
    if (_isRequest && iName == ":authority") {
      _headers["Host"] = iValue;
      return true;
    }
    if (_isRequest && iName == ":protocol") {
      _protocol = iValue;
      return true;
    }
    if (!_isRequest && iName == ":status") {
      _statusCode = static_cast<unsigned int>(std::strtoul(iValue.c_str(), nullptr, 10));
      return true;
    }
    return iName == ":scheme";
  }

  if (_httpMajor > 1 && !countHeader(iName.size() + iValue.size())) {
    return false;
  }
  auto inserted = _headers.emplace(iName, iValue);
  if (!inserted.second) {
    // Same header many times
    const native::text::ci_less less;
    const bool isCookie = !less(iName, "cookie") && !less("cookie", iName);
    const bool isSetCookie = !less(iName, "set-cookie") && !less("set-cookie", iName);
    const bool isHost = !less(iName, "host") && !less("host", iName);
    if (isHost) {
      if (inserted.first->second == iValue) {
        return true; // same as :authority
      }
      _statusOnError = 400;
      return false;
    }
    inserted.first->second += (isCookie ? "; " : isSetCookie ? "\n" : ", ") + iValue;
  }
  return true;
}

bool IncomingMessage::appendBody(const char *buf, size_t len) {
  if (len > _maxBodySize - std::min(_maxBodySize, _body.size())) {
    _statusOnError = 413;
    return false;
  }
  _body.append(buf, len);
  return true;
}

void IncomingMessage::completeHeaders() {
  _headerComplete = true;
  if (_isRequest && _method == HTTP_CONNECT && !_protocol.empty()) {
    _method = HTTP_GET;
    _headers["Upgrade"] = _protocol;
    _extendedConnect = true;
  }
}

void IncomingMessage::completeMessage() {
  _headerComplete = true;
  _messageComplete = true;
  onMessageComplete();
}

void IncomingMessage::setHttpVersion(unsigned short iMajor, unsigned short iMinor) {
  _httpMajor = iMajor;
  _httpMinor = iMinor;
}

} /* namespace http */
} /* namespace native */
