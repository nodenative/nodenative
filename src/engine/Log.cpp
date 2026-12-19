#include "native/engine/Log.hpp"

#include <algorithm>
#include <array>
#include <climits>

namespace native::engine {

namespace {

log::Level levelOf(const ConfigValue &value) {
  const std::optional<log::Level> level = log::levelFromText(value.asString());
  if (!level) {
    throw ConfigError(value.location(), "unknown log level " + value.asString() +
                                            ": trace, debug, info, notice, warning, error, critical or off");
  }
  return *level;
}

} // namespace

log::Options logOptions(const ConfigValue &logging) {
  log::Options options;
  if (logging.isNull()) {
    return options;
  }
  constexpr std::array<std::string_view, 8> Keys{"level",    "levels",  "file",       "maxFileSize",
                                                 "maxFiles", "pattern", "timeFormat", "backendCpu"};
  for (const std::string &key : logging.keys()) {
    if (std::find(Keys.begin(), Keys.end(), key) == Keys.end()) {
      throw ConfigError(logging[key].location(), "unknown key " + key + " in logging");
    }
  }
  if (logging.has("level")) {
    options.level = levelOf(logging["level"]);
  }
  const ConfigValue &levels = logging["levels"];
  if (!levels.isNull()) {
    for (const std::string &name : levels.keys()) {
      options.levels.emplace_back(name, levelOf(levels[name]));
    }
  }
  if (logging.has("file")) {
    options.file = logging["file"].asString();
  }
  if (logging.has("maxFileSize")) {
    options.maxFileSize = logging["maxFileSize"].asUnsigned();
  }
  if (logging.has("maxFiles")) {
    options.maxFiles = uint32_t(logging["maxFiles"].asUnsigned(UINT32_MAX));
  }
  if (logging.has("pattern")) {
    options.pattern = logging["pattern"].asString();
  }
  if (logging.has("timeFormat")) {
    options.timeFormat = logging["timeFormat"].asString();
  }
  if (logging.has("backendCpu")) {
    options.backendCpu = int(logging["backendCpu"].asUnsigned(INT_MAX));
  }
  return options;
}

void setupLog(const ConfigValue &logging) { log::setup(logOptions(logging)); }

} // namespace native::engine
