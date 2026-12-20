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

MessageFilter MessageFilter::fromConfig(const ConfigValue &messages) {
  if (messages.kind() != ConfigValue::Kind::List || messages.size() == 0) {
    throw ConfigError(messages.location(), "messages: a list of message names or /regular expressions/");
  }
  std::vector<std::string> entries;
  for (size_t i = 0; i < messages.size(); ++i) {
    entries.push_back(messages[i].asString());
    try {
      MessageFilter check({entries.back()});
    } catch (const std::invalid_argument &e) {
      throw ConfigError(messages[i].location(), e.what());
    }
  }
  return MessageFilter(entries);
}

int MessageFilter::find(std::string_view name) const {
  for (size_t i = 0; i < _entries.size(); ++i) {
    const Entry &entry = _entries[i];
    if (entry.regex ? std::regex_match(name.begin(), name.end(), *entry.regex) : entry.text == name) {
      return int(i);
    }
  }
  return -1;
}

std::string MessageFilter::describe() const {
  std::string text;
  for (const Entry &entry : _entries) {
    text += (text.empty() ? "" : ", ") + entry.text;
  }
  return text;
}

} // namespace native::engine
