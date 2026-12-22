#include "native/log.hpp"

#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/sinks/ConsoleSink.h>
#include <quill/sinks/FileSink.h>
#include <quill/sinks/RotatingFileSink.h>

#include <array>
#include <memory>
#include <mutex>

namespace native::log {

namespace {

struct State {
  std::mutex mutex;
  Options options;
  std::shared_ptr<quill::Sink> sink;
};

State &state() {
  static State instance;
  return instance;
}

void startBackend(const Options &options) {
  quill::BackendOptions backend;
  backend.thread_name = "nnlog";
  if (options.backendCpu >= 0) {
    backend.cpu_affinity = {uint16_t(options.backendCpu)};
  }
  quill::Backend::start(backend); // once: later calls do nothing
}

std::shared_ptr<quill::Sink> createSink(const Options &options) {
  if (options.file.empty()) {
    return quill::Frontend::create_or_get_sink<quill::ConsoleSink>("nn.console");
  }
  if (options.maxFileSize > 0) {
    quill::RotatingFileSinkConfig config;
    config.set_open_mode('a');
    config.set_rotation_max_file_size(options.maxFileSize);
    config.set_max_backup_files(options.maxFiles);
    return quill::Frontend::create_or_get_sink<quill::RotatingFileSink>(options.file, config);
  }
  quill::FileSinkConfig config;
  config.set_open_mode('a');
  return quill::Frontend::create_or_get_sink<quill::FileSink>(options.file, config);
}

constexpr std::array<std::pair<std::string_view, Level>, 8> LevelNames{{
    {"trace", Level::TraceL1},
    {"debug", Level::Debug},
    {"info", Level::Info},
    {"notice", Level::Notice},
    {"warning", Level::Warning},
    {"error", Level::Error},
    {"critical", Level::Critical},
    {"off", Level::None},
}};

} // namespace

void setup(const Options &options) {
  State &s = state();
  std::lock_guard lock(s.mutex);
  startBackend(options);
  s.options = options;
  s.sink = createSink(options);
}

Logger *logger(std::string_view name) {
  State &s = state();
  std::lock_guard lock(s.mutex);
  if (!s.sink) {
    startBackend(s.options);
    s.sink = createSink(s.options);
  }
  Logger *logger = quill::Frontend::create_or_get_logger(
      std::string(name), s.sink, quill::PatternFormatterOptions{s.options.pattern, s.options.timeFormat});
  Level level = s.options.level;
  for (const auto &[loggerName, loggerLevel] : s.options.levels) {
    if (loggerName == name) {
      level = loggerLevel;
    }
  }
  logger->set_log_level(level);
  return logger;
}

void flush(Logger *logger) {
  if (logger != nullptr && quill::Backend::is_running()) {
    logger->flush_log();
  }
}

void preallocate() { quill::Frontend::preallocate(); }

std::optional<Level> levelFromText(std::string_view text) {
  for (const auto &[name, level] : LevelNames) {
    if (name == text) {
      return level;
    }
  }
  return std::nullopt;
}

std::string_view levelText(Level level) {
  for (const auto &[name, known] : LevelNames) {
    if (known == level) {
      return name;
    }
  }
  return "?";
}

} // namespace native::log
