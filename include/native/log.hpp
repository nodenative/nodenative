#pragma once

// Logging with Quill (https://github.com/odygrd/quill). A log call copies its arguments into a queue of its thread,
// without lock, wakeup or allocation once the queue exists (about 10 to 20 ns); a background thread formats and writes
// them. Arguments are formatted later: pass values, not pointers to memory that changes.
//
//   native::log::Logger *log = native::log::logger("book");
//   NN_LOG_INFO(log, "{} levels for {}", count, name);
//
// The levels below NNATIVE_LOG_COMPILE_LEVEL (CMake) are removed at compile time.

#include <quill/LogMacros.h>
#include <quill/Logger.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace native::log {

using Logger = quill::Logger;
using Level = quill::LogLevel;

struct Options {
  Level level = Level::Info;                         ///< of the loggers without their own level
  std::vector<std::pair<std::string, Level>> levels; ///< level of a logger by name
  std::string file;                                  ///< empty: standard output
  uint64_t maxFileSize = 0;                          ///< more than 0: a new file at this size
  uint32_t maxFiles = 10;                            ///< files kept when rotating
  std::string pattern = "%(time) %(log_level:<8) %(logger:<12) %(message)";
  std::string timeFormat = "%H:%M:%S.%Qus";
  int backendCpu = -1; ///< CPU of the background thread, -1 for any
};

/// Sets the output and levels of the loggers, and starts the background thread. Call it once at startup, before the
/// first logger(): loggers created before keep their output. The CPU of the background thread can only be set by the
/// first call of setup() or logger().
void setup(const Options &options);

/// The logger of a name, created the first time with the options of setup() (standard output if none)
Logger *logger(std::string_view name);

/// Waits until everything logged before on this thread is written. Not on the hot path.
void flush(Logger *logger);

/// Allocates the queue of this thread, which the first log call does otherwise: call it when a thread starts
void preallocate();

/// trace, debug, info, notice, warning, error, critical or off
std::optional<Level> levelFromText(std::string_view text);
std::string_view levelText(Level level);

} // namespace native::log

#define NN_LOG_TRACE(logger, ...) QUILL_LOG_TRACE_L1(logger, __VA_ARGS__)
#define NN_LOG_DEBUG(logger, ...) QUILL_LOG_DEBUG(logger, __VA_ARGS__)
#define NN_LOG_INFO(logger, ...) QUILL_LOG_INFO(logger, __VA_ARGS__)
#define NN_LOG_NOTICE(logger, ...) QUILL_LOG_NOTICE(logger, __VA_ARGS__)
#define NN_LOG_WARNING(logger, ...) QUILL_LOG_WARNING(logger, __VA_ARGS__)
#define NN_LOG_ERROR(logger, ...) QUILL_LOG_ERROR(logger, __VA_ARGS__)
#define NN_LOG_CRITICAL(logger, ...) QUILL_LOG_CRITICAL(logger, __VA_ARGS__)
