#ifndef __NATIVE_URITEMPLATE_HPP__
#define __NATIVE_URITEMPLATE_HPP__

#include "Regex.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace native {

class UriTemplateFormat;
class UriTemplateValue;

/** A template of URI paths: text with parameters.
 *
 *   /users/{id}          {name} or :name (at the start or after '/') matches one segment: [^/]+
 *   /flights/{leg:Leg}   {name:Format} matches the global format Format (UriTemplateFormat), whose own parameters
 *                        become the children of the value
 *
 * The text is a regular expression (ECMAScript) without capturing groups: "(?:a|b)" is allowed, "(a|b)" throws.
 *
 * Templates of text and {name} or :name parameters are matched without a regular expression, in one pass; '.' still
 * matches any character there, as in a regular expression. The others use one, created at the first match.
 */
class UriTemplate {
public:
  /// Throws std::invalid_argument for a capturing group, a parameter name used twice or an unknown format
  UriTemplate(const std::string &iTemplate);

  /// The template of iBaseUriTemplate followed by iTemplateSuffix
  UriTemplate(const UriTemplate &iBaseUriTemplate, const std::string &iTemplateSuffix);

  UriTemplate(const UriTemplate &iOther);
  UriTemplate(UriTemplate &&iOther) noexcept;
  ~UriTemplate();

  /// The template as given
  const std::string &getTemplate() const { return _template; };

  /**
   * @brief Return regex pattern string.
   * @param iForExtraction default false. if true, return regex pattern with capturing groups, false otherwise (to
   * speed-up match operations).
   * @param iAddEndAnchor default true. add end anchor regex flag ("$").
   * @return regex pattern string
   */
  std::string getPattern(const bool iForExtraction = false, const bool iAddEndAnchor = true) const {
    return (iForExtraction ? _extractPattern : _matchPattern) + (iAddEndAnchor ? "$" : "");
  };

  /// The parameter names, in the order of the template
  const std::vector<std::string> &getParams() const { return _params; }

  /// Without parameters and regular expression: it matches only this text
  bool isLiteral() const { return _literal; }

  /// Matched without a regular expression: only text and {name} or :name parameters
  bool isSimple() const { return _simple; }

  /// The format names, one per parameter in the order of getParams(): empty for {name} and :name
  const std::vector<std::string> &getFormatNames() const { return _formatNames; }

  /// What a match must cover of the path
  enum class End {
    Whole,   // the whole path
    Prefix,  // a beginning of the path
    Segments // a beginning that ends at the end of the path or before a '/': "/api" matches "/api/x", not "/apix"
  };

  /**
   * @brief Matches the path from its start, and saves the values of the parameters when oValues is given: the matched
   * text in oValues, each parameter as a child, replacing a child of the same name. Without allocation for a simple
   * template when oValues is nullptr.
   * @param oLength the length of the matched part
   * @return true if the path matches
   */
  bool match(std::string_view iPath, End iEnd, size_t &oLength, UriTemplateValue *oValues = nullptr) const;

  /**
   * @brief Extract data values from URI based on URI template.
   * Extracted data (groups and subgroups) is placed in oValues recursively based on parameter names and format names.
   *
   * @param oValues container where will store extracted values
   * @param iUri URI string for extracting
   * @param iAnchorEnd true: the whole URI must match, false: a beginning of it
   * @return true if URI match, false otherwise
   */
  bool extract(UriTemplateValue &oValues, std::string_view iUri, const bool iAnchorEnd = true) const {
    size_t length;
    return match(iUri, iAnchorEnd ? End::Whole : End::Prefix, length, &oValues);
  }

  /**
   * @brief Return true if iPattern contains at least 1 capturing group
   *
   * @param iPattern patter string to check
   * @return true if iPattern contains capturing group, otherise fale
   */
  static bool ContainCapturingGroup(std::string_view iPattern);

private:
  /// A part of a simple template: text, where '.' matches any character, or a parameter
  struct Part {
    std::string text;
    int param = -1; // index in _params, -1 for text
  };

  void parse();
  bool matchParts(size_t iPart,
                  std::string_view iPath,
                  size_t iPosition,
                  End iEnd,
                  size_t &oEnd,
                  std::string_view *oCaptures) const;
  bool matchRegex(std::string_view iPath, End iEnd, size_t &oLength, UriTemplateValue *oValues) const;

  // URI template string
  std::string _template;
  // Pattern string for match (without capturing groups)
  std::string _matchPattern;
  // Pattern string for extraction (with capturing groups)
  std::string _extractPattern;
  // parsed parameter vector container
  std::vector<std::string> _params;
  // parsed format name vector container
  std::vector<std::string> _formatNames;
  std::vector<Part> _parts; // of a simple template
  std::string _prefix;      // of a simple template: the text before the first parameter or '.', which every match has
  size_t _minLength = 0;    // of a simple template: of the shortest path it matches
  bool _literal = false;
  bool _simple = false;
  mutable std::unique_ptr<Regex> _matchRegex;   // created at the first match, not simple templates only
  mutable std::unique_ptr<Regex> _extractRegex; // the same, at the first extraction
};

} // namespace native

#endif /* __NATIVE_URITEMPLATE_HPP__ */
