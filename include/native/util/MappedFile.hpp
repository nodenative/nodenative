#pragma once

#include <cstdint>
#include <string>

namespace native::util {

/// A file mapped in memory and shared with the other processes that map it: the memory of a channel that tools and
/// other processes on the host read. In /dev/shm (Linux, a tmpfs) it stays in memory; elsewhere the system writes it
/// back to the disk now and then, which the threads that use it don't wait for. Move only.
class MappedFile {
public:
  MappedFile() = default;
  MappedFile(MappedFile &&other) noexcept;
  MappedFile &operator=(MappedFile &&other) noexcept;
  ~MappedFile() { close(); }

  /// Creates the file, replacing one of the same path, with size bytes of zeros, mapped to read and write. Every page
  /// is written once here, so the first writes of the channel don't fault. The file is removed when this is destroyed,
  /// unless keep(). Throws std::system_error.
  static MappedFile create(std::string path, uint64_t size);
  /// Maps an existing file, read only. Throws std::system_error.
  static MappedFile open(std::string path);

  void *data() { return _data; }
  const void *data() const { return _data; }
  uint64_t size() const { return _size; }
  const std::string &path() const { return _path; }
  bool writable() const { return _owner; }
  /// Moves the file to path, replacing one there. A reader that opens path then finds the file with what was written
  /// before: create() under another name, write, rename() publishes it whole. Throws std::system_error.
  void rename(std::string path);
  /// The file stays after this is destroyed
  void keep() { _owner = false; }
  /// Whether path() still names this file: false once it was removed or replaced, even by a file of the same
  /// content. A file that a process maps keeps its inode, so another file can't have it meanwhile
  bool atPath() const;
  /// Unmaps, and removes the file if created here
  void close();

private:
  std::string _path;
  void *_data = nullptr;
  uint64_t _size = 0;
  uint64_t _device = 0, _inode = 0;
  bool _owner = false;
};

} // namespace native::util
