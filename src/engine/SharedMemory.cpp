#include "native/engine/SharedMemory.hpp"
#include "native/util/Cpu.hpp"
#include "native/util/NanoTime.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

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
  if (DIR *dir = ::opendir(path.c_str())) {
    while (const dirent *entry = ::readdir(dir)) {
      const std::string_view name = entry->d_name;
      if (name != "." && name != "..") {
        names.emplace_back(name);
      }
    }
    ::closedir(dir);
  }
  std::ranges::sort(names);
  return names;
}

int64_t readPid(int fd) {
  char text[32] = {};
  const ssize_t read = ::pread(fd, text, sizeof(text) - 1, 0);
  return read > 0 ? std::strtoll(text, nullptr, 10) : 0;
}

/// True when a process holds the lock of the folder
bool locked(const std::string &path, int64_t *pid) {
  const int fd = ::open((path + "/" + std::string(LockFile)).c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  *pid = readPid(fd);
  const bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
  ::close(fd); // releases the shared lock if it took it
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
#ifdef __linux__
  return "/dev/shm";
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
  if (::mkdir(_path.c_str(), 0755) != 0 && errno != EEXIST) {
    throw std::system_error(errno, std::generic_category(), "shared memory: can't create " + _path);
  }
  const std::string lock = _path + "/" + std::string(LockFile);
  _lock = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (_lock < 0) {
    throw std::system_error(errno, std::generic_category(), "shared memory: can't open " + lock);
  }
  if (::flock(_lock, LOCK_EX | LOCK_NB) != 0) {
    const int error = errno;
    const int64_t pid = readPid(_lock);
    ::close(_lock);
    if (error == EWOULDBLOCK) {
      throw std::runtime_error("shared memory: instance " + _instance + " runs already, in process " +
                               std::to_string(pid) + " (" + _path + ")");
    }
    throw std::system_error(error, std::generic_category(), "shared memory: can't lock " + lock);
  }
  // What a process that ended left
  for (const std::string &name : filesIn(_path)) {
    if (name != LockFile) {
      ::unlink((_path + "/" + name).c_str());
    }
  }
  const std::string pid = std::to_string(::getpid()) + "\n";
  if (::ftruncate(_lock, 0) != 0 || ::pwrite(_lock, pid.data(), pid.size(), 0) != ssize_t(pid.size())) {
    const int error = errno;
    ::close(_lock);
    throw std::system_error(error, std::generic_category(), "shared memory: can't write " + lock);
  }
}

SharedMemory::~SharedMemory() {
  for (const std::string &name : filesIn(_path)) {
    if (name != LockFile) {
      ::unlink((_path + "/" + name).c_str());
    }
  }
  ::unlink((_path + "/" + std::string(LockFile)).c_str());
  ::rmdir(_path.c_str());
  ::close(_lock);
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
  header.pid = ::getpid();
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
    struct stat status{};
    if (::stat(instance.path.c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) {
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
