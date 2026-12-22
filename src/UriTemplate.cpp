#include "native/UriTemplate.hpp"

#include "native/UriTemplateFormat.hpp"
#include "native/UriTemplateValue.hpp"
#include "native/helper/trace.hpp"

#include <array>
#include <cstring>
#include <stdexcept>

namespace {

// The pattern of {name} and :name
constexpr const char *SegmentPattern = "[^/]+";

bool isNameStart(const char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

/// The syntax of regular expressions, without '.': a text without it is matched as text
bool isRegexSyntax(const char c) { return c != '\0' && std::strchr("\\^$|?*+()[]{}", c) != nullptr; }

/// Saves the groups of a match into ioParsedValues, recursively by the formats of the parameters
void saveValues(native::UriTemplateValue &ioParsedValues,
                int &ioPosition,
                const native::Smatch &iMatchResults,
                const std::vector<std::string> &iParams,
                const std::vector<std::string> &iFormatNames) {
  for (std::vector<std::string>::size_type i = 0; i < iParams.size(); ++i) {
    native::UriTemplateValue &childValue = ioParsedValues.addChild(iParams[i], iMatchResults.str(ioPosition++), true);
    if (iFormatNames[i].empty()) {
      continue;
    }
    const native::UriTemplate &uriTemplate = native::UriTemplateFormat::GetGlobalFormat(iFormatNames[i]).getTemplate();
    saveValues(childValue, ioPosition, iMatchResults, uriTemplate.getParams(), uriTemplate.getFormatNames());
  }
}

/// The end of a match is allowed
bool endsWell(std::string_view iPath, const size_t iEnd, const native::UriTemplate::End iMode) {
  switch (iMode) {
  case native::UriTemplate::End::Whole:
    return iEnd == iPath.size();
  case native::UriTemplate::End::Prefix:
    return true;
  case native::UriTemplate::End::Segments:
    return iEnd == iPath.size() || iPath[iEnd] == '/' || (iEnd > 0 && iPath[iEnd - 1] == '/');
  }
  return false;
}

} // namespace

namespace native {

UriTemplate::UriTemplate(const std::string &iTemplate) : _template(iTemplate) { parse(); }

UriTemplate::UriTemplate(const UriTemplate &iBaseUriTemplate, const std::string &iTemplateSuffix)
    : _template(iBaseUriTemplate.getTemplate() + iTemplateSuffix) {
  parse();
}

UriTemplate::UriTemplate(const UriTemplate &iOther)
    : _template(iOther._template), _matchPattern(iOther._matchPattern), _extractPattern(iOther._extractPattern),
      _params(iOther._params), _formatNames(iOther._formatNames), _parts(iOther._parts), _prefix(iOther._prefix),
      _minLength(iOther._minLength), _literal(iOther._literal), _simple(iOther._simple) {}

UriTemplate::UriTemplate(UriTemplate &&iOther) noexcept = default;
UriTemplate::~UriTemplate() = default;

void UriTemplate::parse() {
  if (ContainCapturingGroup(_template)) {
    throw std::invalid_argument("URI template \"" + _template + "\" has a capturing group: use (?:...)");
  }
  _simple = true;
  bool regexText = false; // the text has syntax of regular expressions
  bool dot = false;
  std::string text; // since the last parameter

  const auto addText = [&]() {
    _matchPattern += text;
    _extractPattern += text;
    if (!text.empty()) {
      _parts.push_back(Part{std::move(text), -1});
    }
    text.clear();
  };

  const std::string_view source(_template);
  size_t i = 0;
  while (i < source.size()) {
    const char c = source[i];
    std::string_view name;
    std::string_view format;
    size_t next = std::string_view::npos;
    if (c == '{' && i + 1 < source.size() && isNameStart(source[i + 1])) {
      const size_t close = source.find('}', i + 1);
      if (close != std::string_view::npos) {
        const std::string_view inside = source.substr(i + 1, close - i - 1);
        const size_t colon = inside.find(':');
        name = inside.substr(0, colon);
        format = colon == std::string_view::npos ? std::string_view() : inside.substr(colon + 1);
        next = close + 1;
      }
    } else if (c == ':' && (i == 0 || source[i - 1] == '/') && i + 1 < source.size() && isNameStart(source[i + 1])) {
      const size_t slash = source.find('/', i + 1);
      name = source.substr(i + 1, slash == std::string_view::npos ? std::string_view::npos : slash - i - 1);
      next = slash == std::string_view::npos ? source.size() : slash;
    }
    if (next == std::string_view::npos) {
      regexText = regexText || isRegexSyntax(c);
      dot = dot || c == '.';
      text += c;
      ++i;
      continue;
    }

    for (const std::string &other : _params) {
      if (other == name) {
        throw std::invalid_argument("URI template \"" + _template + "\" has the parameter " + std::string(name) +
                                    " twice");
      }
    }
    addText();
    _params.emplace_back(name);
    _formatNames.emplace_back(format);
    if (format.empty()) {
      _matchPattern += SegmentPattern;
      _extractPattern += std::string("(") + SegmentPattern + ")";
      _parts.push_back(Part{std::string(), int(_params.size() - 1)});
    } else {
      // Throws for an unknown format
      const UriTemplateFormat &globalFormat = UriTemplateFormat::GetGlobalFormat(std::string(format));
      _matchPattern += globalFormat.getPattern();
      _extractPattern += globalFormat.getPattern(true);
      _simple = false;
    }
    i = next;
  }
  addText();
  _simple = _simple && !regexText;
  _literal = _params.empty() && !regexText && !dot;
  if (!_simple) {
    _parts.clear();
    return;
  }
  bool inPrefix = true;
  for (const Part &part : _parts) {
    _minLength += part.param < 0 ? part.text.size() : 1;
    if (inPrefix && part.param < 0) {
      const size_t dotAt = part.text.find('.');
      _prefix += part.text.substr(0, dotAt);
      inPrefix = dotAt == std::string::npos;
    } else {
      inPrefix = false;
    }
  }
}

bool UriTemplate::matchParts(const size_t iPart,
                             std::string_view iPath,
                             size_t iPosition,
                             const End iEnd,
                             size_t &oEnd,
                             std::string_view *oCaptures) const {
  size_t part = iPart;
  for (; part < _parts.size() && _parts[part].param < 0; ++part) {
    const std::string &text = _parts[part].text;
    if (iPath.size() - iPosition < text.size()) {
      return false;
    }
    for (size_t k = 0; k < text.size(); ++k) {
      if (text[k] != iPath[iPosition + k] && text[k] != '.') {
        return false;
      }
    }
    iPosition += text.size();
  }
  if (part == _parts.size()) {
    if (!endsWell(iPath, iPosition, iEnd)) {
      return false;
    }
    oEnd = iPosition;
    return true;
  }

  // A parameter: one or more characters of the segment, the most that lets the rest match
  size_t segmentEnd = iPath.find('/', iPosition);
  if (segmentEnd == std::string_view::npos) {
    segmentEnd = iPath.size();
  }
  // Only the whole segment can be followed by the end or by a '/'
  const bool wholeSegment = part + 1 == _parts.size() || _parts[part + 1].text.starts_with('/');
  const size_t shortest = wholeSegment ? segmentEnd : iPosition + 1;
  for (size_t end = segmentEnd; end >= shortest && end > iPosition; --end) {
    if (matchParts(part + 1, iPath, end, iEnd, oEnd, oCaptures)) {
      if (oCaptures != nullptr) {
        oCaptures[_parts[part].param] = iPath.substr(iPosition, end - iPosition);
      }
      return true;
    }
  }
  return false;
}

bool UriTemplate::matchRegex(std::string_view iPath, const End iEnd, size_t &oLength, UriTemplateValue *oValues) const {
  std::unique_ptr<Regex> &regex = oValues != nullptr ? _extractRegex : _matchRegex;
  if (!regex) {
    regex = Regex::Create(oValues != nullptr ? _extractPattern : _matchPattern);
  }
  const std::string path(iPath);
  std::unique_ptr<Smatch> match;
  if (!regex->match(path, match, iEnd == End::Whole ? Regex::ANCHOR_BOTH : Regex::ANCHOR_START)) {
    return false;
  }
  const size_t length = size_t(match->length());
  if (!endsWell(iPath, length, iEnd)) {
    return false;
  }
  oLength = length;
  if (oValues != nullptr) {
    int position = 0;
    // The value itself is the matched text
    oValues->getString() = match->str(position++);
    saveValues(*oValues, position, *match, _params, _formatNames);
  }
  return true;
}

bool UriTemplate::match(std::string_view iPath, const End iEnd, size_t &oLength, UriTemplateValue *oValues) const {
  if (_literal) {
    if (!iPath.starts_with(_template) || !endsWell(iPath, _template.size(), iEnd)) {
      return false;
    }
    oLength = _template.size();
    if (oValues != nullptr) {
      oValues->getString() = _template;
    }
    return true;
  }
  if (!_simple) {
    return matchRegex(iPath, iEnd, oLength, oValues);
  }
  if (iPath.size() < _minLength || !iPath.starts_with(_prefix)) {
    return false;
  }
  if (oValues == nullptr) {
    return matchParts(0, iPath, 0, iEnd, oLength, nullptr);
  }

  std::array<std::string_view, 8> fixed;
  std::vector<std::string_view> more;
  std::string_view *captures = fixed.data();
  if (_params.size() > fixed.size()) {
    more.resize(_params.size());
    captures = more.data();
  }
  if (!matchParts(0, iPath, 0, iEnd, oLength, captures)) {
    return false;
  }
  oValues->getString().assign(iPath.substr(0, oLength));
  for (size_t i = 0; i < _params.size(); ++i) {
    oValues->addChild(_params[i], captures[i], true);
  }
  return true;
}

bool UriTemplate::ContainCapturingGroup(std::string_view iPattern) {
  bool inClass = false; // in [...], where '(' is a character
  for (size_t i = 0; i < iPattern.size(); ++i) {
    const char c = iPattern[i];
    if (c == '\\') {
      ++i; // an escaped character
    } else if (inClass) {
      inClass = c != ']';
    } else if (c == '[') {
      inClass = true;
      if (i + 1 < iPattern.size() && iPattern[i + 1] == ']') {
        ++i; // "[]...]": the first ']' is a character
      }
    } else if (c == '(' && (i + 1 >= iPattern.size() || iPattern[i + 1] != '?')) {
      return true;
    }
  }
  return false;
}

} /* namespace native */
