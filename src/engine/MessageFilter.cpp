#include "native/engine/MessageFilter.hpp"

#include <stdexcept>

namespace native::engine {

MessageFilter::MessageFilter(const std::vector<std::string> &entries) {
  for (const std::string &text : entries) {
    if (text.empty()) {
      throw std::invalid_argument("an empty message name");
    }
    Entry entry{text, nullptr};
    if (text.size() >= 2 && text.front() == '/' && text.back() == '/') {
      try {
        entry.regex = std::make_shared<const std::regex>(text.substr(1, text.size() - 2), std::regex::ECMAScript);
      } catch (const std::regex_error &e) {
        throw std::invalid_argument("wrong regular expression " + text + ": " + e.what());
      }
    }
    _entries.push_back(std::move(entry));
  }
}

bool MessageFilter::matches(std::string_view name) const {
  for (const Entry &entry : _entries) {
    if (entry.regex ? std::regex_match(name.begin(), name.end(), *entry.regex) : entry.text == name) {
      return true;
    }
  }
  return false;
}

std::string MessageFilter::describe() const {
  std::string text;
  for (const Entry &entry : _entries) {
    text += (text.empty() ? "" : ", ") + entry.text;
  }
  return text;
}

} // namespace native::engine
