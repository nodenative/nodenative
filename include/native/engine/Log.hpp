#pragma once

#include "../log.hpp"
#include "Config.hpp"

namespace native::engine {

/// The log options of the config's logging section (null: the defaults). Throws ConfigError for unknown keys or wrong
/// values.
///   logging:
///     level: info                 # trace, debug, info, notice, warning, error, critical, off
///     levels: { book: debug }     # by logger, a node's logger has its name
///     file: logs/engine.log       # none: standard output
///     maxFileSize: 104857600      # a new file at this size
///     maxFiles: 10
///     pattern: "%(time) %(log_level:<8) %(logger:<12) %(message)"
///     timeFormat: "%H:%M:%S.%Qus"
///     backendCpu: 3               # CPU of the thread that writes
log::Options logOptions(const ConfigValue &logging);

/// log::setup(logOptions(logging)): before the engine and its nodes are created
void setupLog(const ConfigValue &logging);

} // namespace native::engine
