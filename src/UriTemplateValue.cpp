#include "native/UriTemplateValue.hpp"

#include <stdexcept>
#include <utility>

using namespace native;

UriTemplateValue::UriTemplateValue(std::string_view iName, std::string_view iValue) : _name(iName), _value(iValue) {}

UriTemplateValue::UriTemplateValue(const UriTemplateValue &other)
    : _name(other._name), _value(other._value), _childValues(other._childValues) {}

UriTemplateValue::UriTemplateValue(UriTemplateValue &&other) noexcept
    : _name(std::move(other._name)), _value(std::move(other._value)), _childValues(std::move(other._childValues)) {}

const UriTemplateValue *UriTemplateValue::find(std::string_view iName) const {
  const ValuesType::const_iterator it = _childValues.find(iName);
  return it == _childValues.end() ? nullptr : &it->second;
}

const UriTemplateValue &UriTemplateValue::operator[](std::string_view iName) const {
  const UriTemplateValue *child = find(iName);
  if (child == nullptr) {
    throw std::out_of_range("no URI template value " + std::string(iName) + " in " +
                            (_name.empty() ? std::string("<no name>") : _name) + " = \"" + _value + "\"");
  }
  return *child;
}

UriTemplateValue &
UriTemplateValue::addChild(std::string_view iName, std::string_view iValue, const bool replaceIfExists) {
  const ValuesType::iterator it = _childValues.find(iName);
  if (it == _childValues.end()) {
    return _childValues.emplace(std::string(iName), UriTemplateValue(iName, iValue)).first->second;
  }
  if (!replaceIfExists) {
    throw std::invalid_argument("URI template value " + std::string(iName) + " exists already");
  }
  it->second._value.assign(iValue);
  it->second._childValues.clear();
  return it->second;
}

bool UriTemplateValue::renameChild(const std::string &oldName, const std::string &newName) {
  const ValuesType::iterator itOld = _childValues.find(oldName);
  if (itOld == _childValues.end() || _childValues.contains(newName)) {
    return false;
  }
  ValuesType::node_type node = _childValues.extract(itOld);
  node.key() = newName;
  node.mapped()._name = newName;
  _childValues.insert(std::move(node));
  return true;
}

bool UriTemplateValue::removeChild(const std::string &name) { return _childValues.erase(name) > 0; }
