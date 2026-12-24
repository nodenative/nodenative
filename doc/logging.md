# Logging

nodenative logs with [Quill](https://github.com/odygrd/quill), a git submodule in `deps/quill`. A log call copies its
arguments into a queue of its thread: no lock, wakeup or allocation once the queue exists, about 10 to 20 ns. A
background thread formats and writes them.

```cpp
#include <native/log.hpp>

native::log::Logger *log = native::log::logger("feed");
NN_LOG_INFO(log, "{} levels for {}", count, name);
NN_LOG_WARNING(log, "gap of {} messages", gap);
```

- Macros: `NN_LOG_TRACE`, `NN_LOG_DEBUG`, `NN_LOG_INFO`, `NN_LOG_NOTICE`, `NN_LOG_WARNING`, `NN_LOG_ERROR`,
  `NN_LOG_CRITICAL`. The format is the one of `std::format`. Quill's `LOG_*` macros are disabled, so they don't clash
  with the application's.
- The arguments are formatted later, on the background thread: pass values, not pointers to memory that changes.
- A logger has a name and a level. Loggers are shared: `logger("feed")` returns the same logger everywhere.
- The first log call of a thread allocates its queue (128 KiB). Call `native::log::preallocate()` when a thread starts
  to keep it off the hot path.
- `native::log::flush(logger)` waits until everything logged before is written. Not on the hot path.
- The levels below `NNATIVE_LOG_COMPILE_LEVEL` are removed at compile time:
  `cmake -DNNATIVE_LOG_COMPILE_LEVEL=INFO` removes the trace and debug calls.

## Setup

`native::log::setup(options)` sets the output of the loggers created after it, and starts the background thread.
Without it, loggers write to standard output at level info.

| `log::Options` | Default | |
|---|---|---|
| `level` | info | of the loggers without their own |
| `levels` | | level by logger name |
| `file` | | empty: standard output |
| `maxFileSize`, `maxFiles` | 0, 10 | with a size, a new file at this size, and the last files kept |
| `pattern`, `timeFormat` | `%(time) %(log_level:<8) %(logger:<12) %(message)`, `%H:%M:%S.%Qus` | Quill's patterns |
| `backendCpu` | -1 | the CPU of the background thread, away from the loops |

The engine reads them from the `logging` section of its config: see [Config](engine/config.md). Each node has a logger
with its name, the engine logs to `engine`, and symbol tables to `symbols` (a key with other values than a symbol has
filled, see [symbols.md](engine/symbols.md)):

```
16:33:49.891141 INFO     engine       starting 2 nodes
16:33:49.891160 INFO     engine       message Book (md.Book v2): published by bookUS; subscribed by risk
16:33:49.891165 WARNING  engine       message Trades has no subscriber
```
