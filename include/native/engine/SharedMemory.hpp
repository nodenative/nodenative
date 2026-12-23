#pragma once

#include "../util/MappedFile.hpp"
#include "Record.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Shared memory: an engine instance puts its symbol tables, and the containers of the nodes that ask for it, in
/// files mapped in memory, which tools and other processes on the host read without slowing the engine down. See
/// doc/engine/shm.md.

namespace native::engine {

/// What a segment holds. Its ShmHeader::params and counters, by kind:
///   Symbols    params capacity, slotSize; counters size
///   Lvc        params cells, valueSize, copies
///   Disruptor  params slots, slotSize, stride, messages, ringOffset: the payload has a ShmMessage per message name
///              (the frame type is its index), then the util::Disruptor at ringOffset. Frames are the SymbolId, then
///              the record in the version of the name, its arrays compacted.
///   ConflatedDisruptor  params slots, slotSize, stride, messages, ringOffset (as Disruptor), cells, copies;
///   symbolType:
///              the payload has a ShmMessage per message name, then a uint64_t per name, the offset of its
///              util::LastValueCache in the payload (cells cells of ShmMessage::valueSize bytes: the SymbolId, then
///              the record), then the util::Disruptor at ringOffset, of keys: uint64_t name << 32 | cell, written
///              after the cell.
enum class ShmKind : uint32_t { Symbols = 1, Lvc = 2, Disruptor = 3, ConflatedDisruptor = 4 };
std::string_view shmKindName(ShmKind kind);

enum class ShmState : uint32_t {
  Starting = 0, ///< the engine fills the segment
  Running = 1,
  Stopped = 2, ///< the engine stopped: what a reader still maps doesn't change anymore
};

/// The first ShmHeader::Size bytes of a segment: what a reader needs to check and read the rest, the payload
struct ShmHeader {
  static constexpr uint64_t Size = 4096;
  static constexpr uint32_t Layout = 1;
  static constexpr char Magic[8] = {'n', 'n', 's', 'h', 'm', 0, 0, 1};

  char magic[8];
  uint32_t layout;
  ShmKind kind;
  uint64_t fileSize;
  int64_t pid;
  int64_t created;    ///< nanoseconds since 1970
  uint32_t cacheLine; ///< util::CacheLineSize of the engine: the payload's layout depends on it
  std::atomic<ShmState> state;
  // The records: the symbols of a table, the messages of an LVC
  TypeId type;
  uint32_t version;
  uint32_t recordSize; ///< RecordInfo::size, to tell another layout of the same version
  uint32_t dims;
  uint32_t maxDims[MaxDims]; ///< capacities of the arrays
  TypeId symbolType;         ///< of the symbols: an LVC's cells
  uint64_t params[8];
  std::atomic<uint64_t> counters[8];
  char instance[64];
  char node[64];
  char name[128]; ///< the message name of an LVC, the symbol type of a table
  char typeName[128];
  char symbolTypeName[128];

  std::string_view text(const char (&field)[64]) const { return {field, strnlen(field, sizeof(field))}; }
  std::string_view text(const char (&field)[128]) const { return {field, strnlen(field, sizeof(field))}; }
  /// Sets type, version, recordSize, dims, maxDims and typeName
  void setRecord(const RecordInfo &info, const uint32_t *capacities);
  /// Throws std::length_error above the size of the field
  static void setText(char *field, size_t size, std::string_view text);
};
static_assert(sizeof(ShmHeader) <= ShmHeader::Size);

/// A message name of a segment that carries several (ShmKind::Disruptor, ConflatedDisruptor)
struct ShmMessage {
  TypeId type;
  uint32_t version;
  uint32_t recordSize;
  uint32_t dims;
  uint32_t maxDims[MaxDims];
  uint32_t valueSize; ///< ConflatedDisruptor: the bytes of a cell's value; 0 otherwise
  char name[128];
  char typeName[128];

  void set(std::string_view message, const RecordInfo &info, const uint32_t *capacities);
  std::string_view text(const char (&field)[128]) const { return {field, strnlen(field, sizeof(field))}; }
};

/// A segment: its header, then the payload, from ShmHeader::Size. The engine's (create()) is removed when it is
/// destroyed, after its state is set to Stopped. Move only.
class ShmSegment {
public:
  ShmSegment() = default;
  ShmSegment(ShmSegment &&) noexcept = default;
  ShmSegment &operator=(ShmSegment &&other) noexcept;
  ~ShmSegment() { stop(); }

  /// Maps a segment read only and checks its header: magic, layout, size, cache line. Throws std::runtime_error.
  static ShmSegment open(const std::string &path);

  bool mapped() const { return _file.data() != nullptr; }
  ShmHeader &header() { return *static_cast<ShmHeader *>(_file.data()); }
  const ShmHeader &header() const { return *static_cast<const ShmHeader *>(_file.data()); }
  void *payload() { return static_cast<std::byte *>(_file.data()) + ShmHeader::Size; }
  const void *payload() const { return static_cast<const std::byte *>(_file.data()) + ShmHeader::Size; }
  uint64_t payloadSize() const { return _file.size() - ShmHeader::Size; }
  const std::string &path() const { return _file.path(); }
  /// Whether its path still names this segment: an instance that runs again makes new files. Not the pid in the
  /// header, which the new process may have too (the first process of a container is 1 at each start)
  bool atPath() const { return _file.atPath(); }
  /// The engine's segment: its readers can read it
  void ready() { header().state.store(ShmState::Running, std::memory_order_release); }

private:
  friend class SharedMemory;
  explicit ShmSegment(util::MappedFile file) : _file(std::move(file)) {}
  void stop();
  util::MappedFile _file;
};

/// The shared memory of an engine instance: the folder <dir>/nodenative.<instance>, with a segment per symbol table
/// and per shared container, and a lock that the process holds while it lives (flock: the system releases it when the
/// process ends, however it ends). Tools find what runs, and the segments of an instance by its name.
class SharedMemory {
public:
  /// Takes the folder of the instance: throws std::runtime_error if a process that runs has it. Removes the segments
  /// that a process which ended left there. dir empty: defaultDir().
  SharedMemory(std::string instance, std::string dir = {});
  /// Removes the segments left, and the folder
  ~SharedMemory();
  SharedMemory(const SharedMemory &) = delete;
  SharedMemory &operator=(const SharedMemory &) = delete;

  /// /dev/shm on Linux (in memory), else $TMPDIR, else /tmp
  static std::string defaultDir();
  /// <dir>/nodenative.<instance>
  static std::string folder(std::string_view dir, std::string_view instance);
  /// The file of a segment: its parts joined by '.', each with the bytes other than letters, digits, '-' and '_'
  /// written %XX. {"lvc", "prices", "Quotes"}: "lvc.prices.Quotes"
  static std::string fileName(std::initializer_list<std::string_view> parts);

  const std::string &instance() const { return _instance; }
  const std::string &dir() const { return _dir; }
  const std::string &path() const { return _path; }

  /// A new segment of payloadSize bytes, zeroed. Its header has magic, layout, kind, fileSize, pid, created, cacheLine
  /// and instance; the caller fills the rest, then calls ready(). Throws std::system_error.
  ShmSegment create(std::string_view file, ShmKind kind, uint64_t payloadSize);

private:
  std::string _instance, _dir, _path;
  intptr_t _lock = -1; ///< the lock file: a descriptor, a HANDLE on Windows
};

/// The shared memory of an instance, as a tool sees it
struct ShmInstance {
  std::string instance;
  std::string path;
  bool running = false;              ///< a process holds its lock
  int64_t pid = 0;                   ///< of the process that took it last
  std::vector<std::string> segments; ///< file names, sorted
};
/// The instances that have a folder in dir, sorted by name
std::vector<ShmInstance> listSharedMemory(const std::string &dir);
std::optional<ShmInstance> findSharedMemory(const std::string &dir, std::string_view instance);
/// Whether a process holds the lock of an instance: opens its lock file, without listing the folder. pid: that process
bool sharedMemoryRunning(const std::string &dir, std::string_view instance, int64_t *pid = nullptr);

} // namespace native::engine
