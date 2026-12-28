#include "native/engine/Main.hpp"
#include "native/crypto/PBKDF2.hpp"
#include "native/crypto/utils.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Log.hpp"

#include <atomic>
#include <functional>
#include <limits>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#endif

namespace native::engine {

namespace {

std::string textOf(const ConfigValue &value) {
  switch (value.kind()) {
  case ConfigValue::Kind::String:
    return value.asString();
  case ConfigValue::Kind::Int:
    return std::to_string(value.asInt());
  case ConfigValue::Kind::Bool:
    return value.asBool() ? "true" : "false";
  case ConfigValue::Kind::Double: {
    std::string text = std::to_string(value.asDouble());
    return text;
  }
  default:
    throw ConfigError(value.location(), "a variable is a text or a number, found " + std::string(value.kindName()));
  }
}

#ifdef _WIN32

// Windows has no SIGINT or SIGTERM: a console program gets Ctrl+C, Ctrl+Break and the close of its window, on a thread
// that the system starts. The main thread waits for the event's number + 1.
std::atomic<int> consoleEvent{0};

BOOL WINAPI onConsoleEvent(DWORD event) {
  consoleEvent.store(int(event) + 1);
  consoleEvent.notify_all();
  if (event == CTRL_CLOSE_EVENT || event == CTRL_LOGOFF_EVENT || event == CTRL_SHUTDOWN_EVENT) {
    // The system ends the process when this returns: wait until the main thread stopped the engine and exits
    Sleep(INFINITE);
  }
  return TRUE;
}

/// Before the engine's threads start
void blockStopSignals() {
  consoleEvent.store(0); // a main before may have failed
  SetConsoleCtrlHandler(onConsoleEvent, TRUE);
}

int waitForStop() {
  consoleEvent.wait(0);
  return consoleEvent.load() - 1;
}

/// What Engine::fail() calls: ends waitForStop()
std::function<void()> wakeOnFail() {
  return [] {
    consoleEvent.store(std::numeric_limits<int>::max());
    consoleEvent.notify_all();
  };
}

/// After the stop: nothing waits (blockStopSignals() starts again from 0)
void drainStopSignals() {}

constexpr const char *StopHint = "running, stop with Ctrl+C";
constexpr const char *StopName = "console event";

#else

sigset_t stopSignals() {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  return signals;
}

/// Before any thread starts, the log's too: threads inherit the mask, so the signals go to sigwait() on this thread
void blockStopSignals() {
  const sigset_t signals = stopSignals();
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
}

int waitForStop() {
  const sigset_t signals = stopSignals();
  int signal = 0;
  sigwait(&signals, &signal);
  return signal;
}

/// What Engine::fail() calls: ends waitForStop() on this thread, which blocked SIGTERM
std::function<void()> wakeOnFail() {
  return [thread = pthread_self()] { pthread_kill(thread, SIGTERM); };
}

/// After the stop: takes the stop signals that came after waitForStop() (Engine::fail() during the stop, a second
/// signal), which stay pending on this thread, and would end the process once a caller of runMain() unblocks them
void drainStopSignals() {
  const sigset_t signals = stopSignals();
  for (;;) {
    sigset_t pending;
    sigpending(&pending);
    if (sigismember(&pending, SIGINT) == 0 && sigismember(&pending, SIGTERM) == 0) {
      return;
    }
    int signal = 0;
    sigwait(&signals, &signal);
  }
}

constexpr const char *StopHint = "running, stop with SIGINT or SIGTERM";
constexpr const char *StopName = "signal";

#endif

} // namespace

MainOptions parseMainOptions(int argc, const char *const *argv) {
  MainOptions options;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    std::string value;
    bool hasValue = false;
    if (arg.starts_with("--") && arg.find('=') != std::string::npos && arg != "--var") {
      value = arg.substr(arg.find('=') + 1);
      arg = arg.substr(0, arg.find('='));
      hasValue = true;
    }
    const auto next = [&]() -> std::string {
      if (hasValue) {
        return value;
      }
      if (i + 1 >= argc) {
        throw std::invalid_argument(arg + " needs a value");
      }
      return argv[++i];
    };
    if (arg == "-c" || arg == "--config") {
      options.config = next();
    } else if (arg == "-i" || arg == "--instance") {
      options.instance = next();
    } else if (arg == "--var") {
      const std::string assignment = next();
      const size_t equal = assignment.find('=');
      if (equal == std::string::npos || equal == 0) {
        throw std::invalid_argument("--var takes NAME=VALUE, not " + assignment);
      }
      options.vars[assignment.substr(0, equal)] = assignment.substr(equal + 1);
    } else if (arg == "--schema") {
      options.schema = next();
    } else if (arg == "--check") {
      options.check = true;
    } else if (arg == "-h" || arg == "--help") {
      options.help = true;
    } else if (arg == "--hash-password") {
      options.hashPassword = true;
    } else if (arg == "--new-token") {
      options.newToken = true;
    } else {
      throw std::invalid_argument("unknown argument " + arg);
    }
  }
  if (options.config.empty() && !options.help && !options.hashPassword && !options.newToken) {
    throw std::invalid_argument("no config: give -c FILE");
  }
  return options;
}

std::string mainUsage(const char *program) {
  return std::string("usage: ") + program +
         " -c FILE [-i NAME] [--var NAME=VALUE]... [--schema FILE] [--check]\n"
         "  -c, --config FILE     the config: .yaml, .yml, .json or .jsonc (JSON with comments)\n"
         "  -i, --instance NAME   the instance, ${arg:instance} in the config, names its shared memory\n"
         "  --var NAME=VALUE      ${var:NAME} in the config, over its vars section\n"
         "  --schema FILE         a JSON Schema that the config must match\n"
         "  --check               start the engine and stop it\n"
         "  --hash-password       write the hash of the password of the input, for a table of users (HTTP)\n"
         "  --new-token           write a random token, and its hash for a table of tokens (HTTP)\n"
         "  -h, --help            this text\n";
}

ConfigValue loadMainConfig(const MainOptions &options) {
  const ConfigValue raw = loadConfigFile(options.config);
  std::map<std::string, std::string, std::less<>> args{{"config", options.config}};
  if (!options.instance.empty()) {
    args["instance"] = options.instance;
  }
  Interpolation interpolation;
  interpolation.addValues("arg", args);

  std::map<std::string, std::string, std::less<>> vars;
  if (raw.kind() == ConfigValue::Kind::Map && raw.has("vars")) {
    const ConfigValue section = interpolation.apply(raw["vars"]);
    if (section.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(section.location(), "vars is a map, found " + std::string(section.kindName()));
    }
    for (const std::string &name : section.keys()) {
      vars[name] = textOf(section[name]);
    }
  }
  for (const auto &[name, value] : options.vars) {
    vars[name] = value;
  }
  interpolation.addValues("var", std::move(vars));
  ConfigValue config = interpolation.apply(raw);
  if (!options.schema.empty()) {
    validateConfig(config, loadConfigFile(options.schema));
  }
  return config;
}

int runMain(
    int argc, const char *const *argv, Registry &registry, std::ostream &err, std::ostream &out, std::istream &in) {
  const char *program = argc > 0 ? argv[0] : "engine";
  MainOptions options;
  try {
    options = parseMainOptions(argc, argv);
  } catch (const std::exception &e) {
    err << program << ": " << e.what() << "\n" << mainUsage(program);
    return 2;
  }
  if (options.help) {
    out << mainUsage(program);
    return 0;
  }
  if (options.hashPassword) {
    std::string password;
    if (!std::getline(in, password) || password.empty()) {
      err << program << ": --hash-password reads the password from the input: no password\n";
      return 2;
    }
    out << crypto::hashPassword(password) << "\n";
    return 0;
  }
  if (options.newToken) {
    const std::string token = crypto::base64Encode(crypto::randomBytes(32), true, false);
    out << "token " << token << "\nhash  " << crypto::toHex(crypto::sha256(token)) << "\n";
    return 0;
  }
  if (!options.check) {
    blockStopSignals();
  }
  log::Logger *logger = nullptr;
  try {
    const ConfigValue config = loadMainConfig(options);
    setupLog(config["logging"]);
    logger = log::logger("main");
    Engine engine(registry);
    engine.setInstance(options.instance);
    engine.configure(config);
    if (!options.check) {
      engine.onFail(wakeOnFail());
    }
    engine.start();
    if (!options.check) {
      NN_LOG_INFO(logger, "{}", StopHint);
      const int stop = waitForStop();
      if (engine.failure().empty()) {
        NN_LOG_INFO(logger, "{} {}", StopName, stop);
      }
    }
    engine.stop();
    if (!options.check) {
      drainStopSignals();
    }
    log::flush(logger);
    if (const std::string failure = engine.failure(); !failure.empty()) {
      err << program << ": " << failure << "\n"; // logged by the engine
      return 1;
    }
    return 0;
  } catch (const std::exception &e) {
    err << program << ": " << e.what() << "\n";
    if (logger != nullptr) {
      NN_LOG_ERROR(logger, "{}", e.what());
      log::flush(logger);
    }
    return 1;
  }
}

} // namespace native::engine
