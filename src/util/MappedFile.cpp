#include "native/util/MappedFile.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace native::util {

namespace {

[[noreturn]] void fail(const std::string &what, const std::string &path) {
  throw std::system_error(errno, std::generic_category(), what + " " + path);
}

} // namespace

MappedFile::MappedFile(MappedFile &&other) noexcept
    : _path(std::move(other._path)), _data(std::exchange(other._data, nullptr)), _size(std::exchange(other._size, 0)),
      _owner(std::exchange(other._owner, false)) {}

MappedFile &MappedFile::operator=(MappedFile &&other) noexcept {
  if (this != &other) {
    close();
    _path = std::move(other._path);
    _data = std::exchange(other._data, nullptr);
    _size = std::exchange(other._size, 0);
    _owner = std::exchange(other._owner, false);
  }
  return *this;
}

MappedFile MappedFile::create(std::string path, uint64_t size) {
  if (size == 0) {
    throw std::system_error(EINVAL, std::generic_category(), "empty mapped file " + path);
  }
  ::unlink(path.c_str()); // a reader that still maps the old file keeps it, unchanged
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    fail("can't create", path);
  }
  if (::ftruncate(fd, off_t(size)) != 0) {
    const int error = errno;
    ::close(fd);
    ::unlink(path.c_str());
    errno = error;
    fail("can't size", path);
  }
  void *data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const int error = errno;
  ::close(fd);
  if (data == MAP_FAILED) {
    ::unlink(path.c_str());
    errno = error;
    fail("can't map", path);
  }
  std::memset(data, 0, size);
  MappedFile file;
  file._path = std::move(path);
  file._data = data;
  file._size = size;
  file._owner = true;
  return file;
}

MappedFile MappedFile::open(std::string path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    fail("can't open", path);
  }
  struct stat status{};
  if (::fstat(fd, &status) != 0 || status.st_size <= 0) {
    const int error = status.st_size <= 0 ? EINVAL : errno;
    ::close(fd);
    errno = error;
    fail("can't map an empty file", path);
  }
  void *data = ::mmap(nullptr, uint64_t(status.st_size), PROT_READ, MAP_SHARED, fd, 0);
  const int error = errno;
  ::close(fd);
  if (data == MAP_FAILED) {
    errno = error;
    fail("can't map", path);
  }
  MappedFile file;
  file._path = std::move(path);
  file._data = data;
  file._size = uint64_t(status.st_size);
  return file;
}

void MappedFile::rename(std::string path) {
  if (::rename(_path.c_str(), path.c_str()) != 0) {
    fail("can't rename " + _path + " to", path);
  }
  _path = std::move(path);
}

void MappedFile::close() {
  if (_data != nullptr) {
    ::munmap(_data, _size);
    _data = nullptr;
    if (_owner) {
      ::unlink(_path.c_str());
    }
  }
  _owner = false;
  _size = 0;
}

} // namespace native::util
