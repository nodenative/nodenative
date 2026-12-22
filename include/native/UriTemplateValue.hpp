#ifndef __NATIVE_URITEMPLATEVALUE_HPP__
#define __NATIVE_URITEMPLATEVALUE_HPP__

#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace native {
/**
 * @brief Key & Value URI template extracted value.
 *
 * @param iKey [description]
 * @param iValue [description]
 *
 * @return [description]
 */
class UriTemplateValue {
public:
  // type of child value container
  typedef std::map<std::string, UriTemplateValue, std::less<>> ValuesType;

  /// Default constructor
  UriTemplateValue() {}

  /**
   * @brief constructor
   *
   * @param iName value name
   * @param iValue value string
   */
  UriTemplateValue(std::string_view iName, std::string_view iValue);
  UriTemplateValue(const UriTemplateValue &other);
  UriTemplateValue(UriTemplateValue &&other) noexcept;
  UriTemplateValue &operator=(const UriTemplateValue &other) = default;
  UriTemplateValue &operator=(UriTemplateValue &&other) noexcept = default;

  /// Returns value name
  std::string &getName() { return _name; }

  /// Returns value string
  std::string &getString() { return _value; }

  /// Clear value class and all child values
  void clear() {
    _name = "";
    _value = "";
    _childValues.clear();
  }

  /// const method of return value name
  const std::string &getName() const { return _name; }

  /// const method of return value string
  const std::string &getString() const { return _value; }

  /**
   * @brief const version of access child value by name
   *
   * @param iName name to access child value
   * @return child value const reference
   * @error std::out_of_range if there is no child of this name
   */
  const UriTemplateValue &operator[](std::string_view iName) const;

  /// The child of this name, nullptr if there is none
  const UriTemplateValue *find(std::string_view iName) const;

  /**
   * @brief Return number of child values
   * @return number of child values
   */
  ValuesType::size_type size() const { return _childValues.size(); }

  /**
   * @brief Add a new child value in the current value
   *
   * @param iName child value name
   * @param iValue child value string
   * @param replaceIfExists replace the current value if exists
   *
   * @return the new created child value reference
   * @error std::invalid_argument if a child has the name and replaceIfExists is false
   */
  UriTemplateValue &addChild(std::string_view iName, std::string_view iValue, const bool replaceIfExists = false);

  /**
   * Rename child
   * @param oldName old name
   * @param newName new Name
   *
   *
   * @return true if the rename was done. False otherwise
   */
  bool renameChild(const std::string &oldName, const std::string &newName);

  /**
   * Remove child
   * @param name child name
   *
   *
   * @return true if the remove was done. False otherwise
   */
  bool removeChild(const std::string &name);

  /**
   * @brief Return child values
   * @return child values
  */
  const ValuesType &getChildValues() const { return _childValues; }

private:
  /// value name
  std::string _name;
  /// value string
  std::string _value;
  // Child values container
  ValuesType _childValues;
};
}

#endif /* __NATIVE_URITEMPLATEVALUE_HPP__ */
