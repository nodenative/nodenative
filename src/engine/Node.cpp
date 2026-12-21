#include "native/engine/Node.hpp"

#include <algorithm>

namespace native::engine {

EngineThread *NodeBase::engineThread() const {
  return _config.thread.empty() ? nullptr : _engine.findThread(_config.thread);
}

std::string NodeBase::publishName(std::string_view role, std::string_view defaultName) {
  return roleName("publish", _publishRoles, role, defaultName);
}

std::string NodeBase::subscribeName(std::string_view role, std::string_view defaultName) {
  return roleName("subscribe", _subscribeRoles, role, defaultName);
}

std::string NodeBase::roleName(const char *kind, std::vector<std::string> &used, std::string_view role,
                               std::string_view defaultName) {
  if (std::ranges::find(used, role) == used.end()) {
    used.emplace_back(role);
  }
  const ConfigValue &roles = config()[kind];
  const ConfigValue &name = roles[role];
  if (!name.isNull()) {
    if (name.asString().empty()) {
      throw ConfigError(name.location(), "node " + this->name() + " has an empty message name for its " + kind +
                                             " role " + std::string(role));
    }
    return name.asString();
  }
  if (defaultName.empty()) {
    throw ConfigError(roles.isNull() ? config().location() : roles.location(),
                      "node " + this->name() + " has no message name for its " + kind + " role " + std::string(role) +
                          ": give it in " + kind + ": { " + std::string(role) + ": <message name> }");
  }
  return std::string(defaultName);
}

void NodeBase::checkRoles() {
  const auto check = [this](const char *kind, const std::vector<std::string> &used) {
    const ConfigValue &roles = config()[kind];
    if (roles.isNull()) {
      return;
    }
    if (roles.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(roles.location(), std::string(kind) + " of node " + name() +
                                              " is a map from its roles to message names, found " +
                                              std::string(roles.kindName()));
    }
    for (const std::string &role : roles.keys()) {
      if (std::ranges::find(used, role) == used.end()) {
        throw ConfigError(roles[role].location(), "node " + name() + " of type " + type() + " has no " + kind +
                                                      " role " + role);
      }
    }
  };
  check("publish", _publishRoles);
  check("subscribe", _subscribeRoles);
}

} // namespace native::engine
