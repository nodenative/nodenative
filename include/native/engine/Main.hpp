#pragma once

#include "ConfigFile.hpp"
#include "Registry.hpp"

#include <iostream>
#include <map>
#include <string>

namespace native::engine {

/// The command line of an engine
struct MainOptions {
  std::string config;                                  ///< -c, --config FILE: .yaml, .yml, .json or .jsonc
  std::string instance;                                ///< -i, --instance NAME: ${arg:instance}
  std::map<std::string, std::string, std::less<>> vars; ///< --var NAME=VALUE: ${var:NAME}, over the vars section
  std::string schema;                                  ///< --schema FILE: a JSON Schema the config must match
  bool check = false;                                  ///< --check: start and stop, e.g. to test a config
  bool help = false;                                   ///< -h, --help
  /// --hash-password: the hash of the password read from the input, for a table of users
  bool hashPassword = false;
  /// --new-token: a random token and its hash, for TokenAuth
  bool newToken = false;
};

/// Throws std::invalid_argument for a wrong command line
MainOptions parseMainOptions(int argc, const char *const *argv);
std::string mainUsage(const char *program);

/// The config of the command line: reads the file, then replaces ${env:...}, ${arg:instance}, ${arg:config} and
/// ${var:...} (the vars section of the config, which can use env and arg, and --var), then checks the schema. Throws
/// ConfigError.
ConfigValue loadMainConfig(const MainOptions &options);

/// What the main() of nodenative_engine_main does, for an application with its own main(): reads the command line and
/// the config, sets up the log, creates the engine with the types of the registry and starts it, then stops it on
/// SIGINT or SIGTERM. Returns 0, 1 after an error (written to err and to the log), or 2 for a wrong command line.
/// --hash-password and --new-token only write to out, without a config.
int runMain(int argc,
            const char *const *argv,
            Registry &registry = Registry::instance(),
            std::ostream &err = std::cerr,
            std::ostream &out = std::cout,
            std::istream &in = std::cin);

} // namespace native::engine
