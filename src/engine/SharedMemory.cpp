#include "native/engine/SharedMemory.hpp"
#include "native/util/Cpu.hpp"
#include "native/util/NanoTime.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace native::engine {

namespace {

constexpr std::string_view FolderPrefix = "nodenative.";
constexpr std::string_view LockFile = "lock";
constexpr std::string_view NewPrefix = ".new."; // a segment that create() is still writing

bool validInstance(std::string_view instance) {
  return !instance.empty() && instance.size() <= 63 && instance != "." && instance != ".." &&
         std::ranges::all_of(instance, [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                  c == '.';
         });
}

std::vector<std::string> filesIn(const std::string &path) {
  std::vector<std::string> names;
  std::error_code error;
  for (std::filesystem::directory_iterator it(path, error), end; !error && it != end; it.increment(error)) {
    names.push_back(it->path().filename().string());
  }
  std::ranges::sort(names);
  return names;
}

void removeFile(const std::string &path) {
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
}

// The lock file of a folder: the process that runs the instance holds a lock on it, and wrote its pid in it. The lock
// ends with the process, however it ends.
#ifdef _WIN32

// Windows locks are mandatory: a locked byte can't be read. The lock is on a byte far beyond the pid, which the
// other processes read.
using LockHandle = HANDLE;

LockHandle toHandle(intptr_t lock) { return reinterpret_cast<HANDLE>(lock); }
intptr_t fromHandle(LockHandle handle) { return reinterpret_cast<intptr_t>(handle); }
bool valid(LockHandle handle) { return handle != INVALID_HANDLE_VALUE; }
int lastError() { return int(GetLastError()); }
const std::error_category &errorCategory() { return std::system_category(); }
bool heldByAnother(int error) { return error == ERROR_LOCK_VIOLATION; }
int64_t currentPid() { return int64_t(GetCurrentProcessId()); }

LockHandle openLock(const std::string &path, bool create) {
  return CreateFileW(std::filesystem::path(path).c_str(), create ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

OVERLAPPED lockedByte() {
  OVERLAPPED at{};
  at.OffsetHigh = 0x40000000;
  return at;
}

/// 0 when locked, or the error: heldByAnother() when another process holds it
int tryLock(LockHandle file, bool exclusive) {
  OVERLAPPED at = lockedByte();
  return LockFileEx(file, (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0) | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at)
             ? 0
             : lastError();
}

void closeLock(LockHandle file) { CloseHandle(file); } // releases its locks

int64_t readPid(LockHandle file) {
  char text[32] = {};
  OVERLAPPED at{};
  DWORD read = 0;
  return ReadFile(file, text, sizeof(text) - 1, &read, &at) && read > 0 ? std::strtoll(text, nullptr, 10) : 0;
}

bool writePid(LockHandle file, const std::string &pid) {
  OVERLAPPED at{};
  DWORD written = 0;
  return SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN) && SetEndOfFile(file) &&
         WriteFile(file, pid.data(), DWORD(pid.size()), &written, &at) && written == pid.size();
}

#else

using LockHandle = int;

LockHandle toHandle(intptr_t lock) { return int(lock); }
intptr_t fromHandle(LockHandle handle) { return handle; }
bool valid(LockHandle handle) { return handle >= 0; }
int lastError() { return errno; }
const std::error_category &errorCategory() { return std::generic_category(); }
bool heldByAnother(int error) { return error == EWOULDBLOCK; }
int64_t currentPid() { return int64_t(::getpid()); }

LockHandle openLock(const std::string &path, bool create) {
  return create ? ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644) : ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
}

int tryLock(LockHandle fd, bool exclusive) {
  return ::flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0 ? 0 : errno;
}

void closeLock(LockHandle fd) { ::close(fd); } // releases its locks

int64_t readPid(LockHandle fd) {
  char text[32] = {};
  const ssize_t read = ::pread(fd, text, sizeof(text) - 1, 0);
  return read > 0 ? std::strtoll(text, nullptr, 10) : 0;
}

bool writePid(LockHandle fd, const std::string &pid) {
  return ::ftruncate(fd, 0) == 0 && ::pwrite(fd, pid.data(), pid.size(), 0) == ssize_t(pid.size());
}

#endif

/// True when a process holds the lock of the folder
bool locked(const std::string &path, int64_t *pid) {
  const LockHandle file = openLock(path + "/" + std::string(LockFile), false);
  if (!valid(file)) {
    return false;
  }
  *pid = readPid(file);
  const bool held = heldByAnother(tryLock(file, false));
  closeLock(file); // releases the shared lock if it took it
  return held;
}

} // namespace

std::string_view shmKindName(ShmKind kind) {
  switch (kind) {
  case ShmKind::Symbols:
    return "symbols";
  case ShmKind::Lvc:
    return "lvc";
  case ShmKind::Disruptor:
    return "disruptor";
  case ShmKind::ConflatedDisruptor:
    return "conflated disruptor";
  }
  return "unknown";
}

void ShmHeader::setText(char *field, size_t size, std::string_view text) {
  if (text.size() >= size) {
    throw std::length_error("shared memory: " + std::string(text) + " is longer than " + std::to_string(size - 1) +
                            " characters");
  }
  std::memcpy(field, text.data(), text.size());
  field[text.size()] = 0;
}

void ShmHeader::setRecord(const RecordInfo &info, const uint32_t *capacities) {
  type = info.id;
  version = info.version;
  recordSize = info.size;
  dims = info.dims;
  for (uint32_t k = 0; k < info.dims; ++k) {
    maxDims[k] = capacities[k];
  }
  setText(typeName, sizeof(typeName), info.type);
}

void ShmMessage::set(std::string_view message, const RecordInfo &info, const uint32_t *capacities) {
  type = info.id;
  version = info.version;
  recordSize = info.size;
  dims = info.dims;
  for (uint32_t k = 0; k < info.dims; ++k) {
    maxDims[k] = capacities[k];
  }
  ShmHeader::setText(name, sizeof(name), message);
  ShmHeader::setText(typeName, sizeof(typeName), info.type);
}

// ShmSegment

ShmSegment &ShmSegment::operator=(ShmSegment &&other) noexcept {
  if (this != &other) {
    stop();
    _file = std::move(other._file);
  }
  return *this;
}

void ShmSegment::stop() {
  if (mapped() && _file.writable()) {
    header().state.store(ShmState::Stopped, std::memory_order_release);
  }
  _file.close();
}

ShmSegment ShmSegment::open(const std::string &path) {
  util::MappedFile file = util::MappedFile::open(path);
  const auto fail = [&](const std::string &why) { throw std::runtime_error(path + ": " + why); };
  if (file.size() < ShmHeader::Size) {
    fail("not a segment of shared memory, too small");
  }
  const auto &header = *static_cast<const ShmHeader *>(file.data());
  if (std::memcmp(header.magic, ShmHeader::Magic, sizeof(header.magic)) != 0) {
    fail("not a segment of shared memory");
  }
  if (header.layout != ShmHeader::Layout) {
    fail("layout " + std::to_string(header.layout) + " of shared memory, this program reads " +
         std::to_string(ShmHeader::Layout));
  }
  if (header.fileSize != file.size()) {
    fail("size " + std::to_string(file.size()) + ", the header says " + std::to_string(header.fileSize));
  }
  if (header.cacheLine != util::CacheLineSize) {
    fail("written with cache lines of " + std::to_string(header.cacheLine) + " bytes, this program uses " +
         std::to_string(util::CacheLineSize));
  }
  return ShmSegment(std::move(file));
}

// SharedMemory

std::string SharedMemory::defaultDir() {
#if defined(__linux__)
  return "/dev/shm";
#elif defined(_WIN32)
  std::error_code error;
  std::string dir = std::filesystem::temp_directory_path(error).generic_string();
  while (dir.size() > 3 && dir.back() == '/') { // not the one of C:/
    dir.pop_back();
  }
  return dir;
#else
  const char *tmp = std::getenv("TMPDIR");
  std::string dir = tmp != nullptr && *tmp != 0 ? tmp : "/tmp";
  while (dir.size() > 1 && dir.back() == '/') {
    dir.pop_back();
  }
  return dir;
#endif
}

std::string SharedMemory::folder(std::string_view dir, std::string_view instance) {
  return std::string(dir) + "/" + std::string(FolderPrefix) + std::string(instance);
}

std::string SharedMemory::fileName(std::initializer_list<std::string_view> parts) {
  static constexpr char Hex[] = "0123456789ABCDEF";
  std::string name;
  for (const std::string_view part : parts) {
    if (!name.empty()) {
      name += '.';
    }
    for (const char c : part) {
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
        name += c;
      } else {
        name += '%';
        name += Hex[static_cast<unsigned char>(c) >> 4];
        name += Hex[static_cast<unsigned char>(c) & 15];
      }
    }
  }
  return name;
}

SharedMemory::SharedMemory(std::string instance, std::string dir)
    : _instance(std::move(instance)), _dir(dir.empty() ? defaultDir() : std::move(dir)) {
  if (!validInstance(_instance)) {
    throw std::invalid_argument("shared memory: the instance " + _instance +
                                " has 1 to 63 letters, digits, '-', '_' and '.'");
  }
  _path = folder(_dir, _instance);
  std::error_code made;
  std::filesystem::create_directory(_path, made);
  if (made) {
    throw std::system_error(made, "shared memory: can't create " + _path);
  }
  const std::string lock = _path + "/" + std::string(LockFile);
  const LockHandle file = openLock(lock, true);
  if (!valid(file)) {
    throw std::system_error(lastError(), errorCategory(), "shared memory: can't open " + lock);
  }
  if (const int error = tryLock(file, true)) {
    const int64_t pid = readPid(file);
    closeLock(file);
    if (heldByAnother(error)) {
      throw std::runtime_error("shared memory: instance " + _instance + " runs already, in process " +
                               std::to_string(pid) + " (" + _path + ")");
    }
    throw std::system_error(error, errorCategory(), "shared memory: can't lock " + lock);
  }
  // What a process that ended left
  for (const std::string &name : filesIn(_path)) {
    if (name != LockFile) {
      removeFile(_path + "/" + name);
    }
  }
  if (!writePid(file, std::to_string(currentPid()) + "\n")) {
    const int error = lastError();
    closeLock(file);
    throw std::system_error(error, errorCategory(), "shared memory: can't write " + lock);
  }
  _lock = fromHandle(file);
}

SharedMemory::~SharedMemory() {
  for (const std::string &name : filesIn(_path)) {
    if (name != LockFile) {
      removeFile(_path + "/" + name);
    }
  }
  removeFile(_path + "/" + std::string(LockFile));
  std::error_code ignored;
  std::filesystem::remove(_path, ignored); // the folder, once empty
  closeLock(toHandle(_lock));
}

ShmSegment SharedMemory::create(std::string_view file, ShmKind kind, uint64_t payloadSize) {
  // Made under a hidden name, then renamed: a reader never opens a file whose header is still zeros
  ShmSegment segment(util::MappedFile::create(_path + "/" + std::string(NewPrefix) + std::string(file),
                                              ShmHeader::Size + payloadSize));
  ShmHeader &header = *new (segment._file.data()) ShmHeader{};
  std::memcpy(header.magic, ShmHeader::Magic, sizeof(header.magic));
  header.layout = ShmHeader::Layout;
  header.kind = kind;
  header.fileSize = segment._file.size();
  header.pid = currentPid();
  header.created = util::nanoNow().time_since_epoch().count();
  header.cacheLine = uint32_t(util::CacheLineSize);
  ShmHeader::setText(header.instance, sizeof(header.instance), _instance);
  segment._file.rename(_path + "/" + std::string(file));
  return segment;
}

std::vector<ShmInstance> listSharedMemory(const std::string &dir) {
  std::vector<ShmInstance> instances;
  for (const std::string &name : filesIn(dir)) {
    if (!name.starts_with(FolderPrefix)) {
      continue;
    }
    ShmInstance instance;
    instance.instance = name.substr(FolderPrefix.size());
    instance.path = dir + "/" + name;
    std::error_code error;
    if (!std::filesystem::is_directory(instance.path, error)) {
      continue;
    }
    instance.running = locked(instance.path, &instance.pid);
    for (std::string &file : filesIn(instance.path)) {
      if (file != LockFile && !file.starts_with(NewPrefix)) {
        instance.segments.push_back(std::move(file));
      }
    }
    instances.push_back(std::move(instance));
  }
  return instances;
}

bool sharedMemoryRunning(const std::string &dir, std::string_view instance, int64_t *pid) {
  int64_t holder = 0;
  const bool running = locked(SharedMemory::folder(dir, instance), &holder);
  if (pid != nullptr) {
    *pid = holder;
  }
  return running;
}

std::optional<ShmInstance> findSharedMemory(const std::string &dir, std::string_view instance) {
  for (ShmInstance &found : listSharedMemory(dir)) {
    if (found.instance == instance) {
      return std::move(found);
    }
  }
  return std::nullopt;
}

} // namespace native::engine
