#include "native/util/MappedFile.hpp"

#include <cerrno>
#include <cstring>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace native::util {

MappedFile::MappedFile(MappedFile &&other) noexcept
    : _path(std::move(other._path)), _data(std::exchange(other._data, nullptr)), _size(std::exchange(other._size, 0)),
      _device(std::exchange(other._device, 0)), _inode(std::exchange(other._inode, 0)),
      _owner(std::exchange(other._owner, false)) {}

MappedFile &MappedFile::operator=(MappedFile &&other) noexcept {
  if (this != &other) {
    close();
    _path = std::move(other._path);
    _data = std::exchange(other._data, nullptr);
    _size = std::exchange(other._size, 0);
    _device = std::exchange(other._device, 0);
    _inode = std::exchange(other._inode, 0);
    _owner = std::exchange(other._owner, false);
  }
  return *this;
}

#ifdef _WIN32

// Windows: the handles share reading, writing and removal, and a file is removed and renamed with the semantics of
// POSIX (Windows 10 1809 and later, NTFS): its name is free at once, while the processes that map it keep it.

namespace {

[[noreturn]] void fail(const std::string &what, const std::string &path, DWORD error = GetLastError()) {
  throw std::system_error(int(error), std::system_category(), what + " " + path);
}

std::wstring wide(const std::string &text) {
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
  std::wstring result(size_t(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), size);
  return result;
}

constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
// FileDispositionInfoEx and FileRenameInfoEx of the Windows SDK, which mingw-w64's headers lack
constexpr auto DispositionInfoEx = FILE_INFO_BY_HANDLE_CLASS(21);
constexpr auto RenameInfoEx = FILE_INFO_BY_HANDLE_CLASS(22);

/// The volume and the index of an open file: what st_dev and st_ino are on POSIX
bool identity(HANDLE file, uint64_t &device, uint64_t &index) {
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file, &info)) {
    return false;
  }
  device = info.dwVolumeSerialNumber;
  index = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
  return true;
}

/// Removes the name at once, as unlink(); false if there is no file
bool removeFile(const std::wstring &path) {
  HANDLE file =
      CreateFileW(path.c_str(), DELETE, ShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  FILE_DISPOSITION_INFO_EX disposition{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
  bool removed = SetFileInformationByHandle(file, DispositionInfoEx, &disposition, sizeof(disposition));
  CloseHandle(file);
  return removed || DeleteFileW(path.c_str());
}

} // namespace

MappedFile MappedFile::create(std::string path, uint64_t size) {
  if (size == 0) {
    throw std::system_error(EINVAL, std::generic_category(), "empty mapped file " + path);
  }
  const std::wstring name = wide(path);
  removeFile(name); // a reader that still maps the old file keeps it, unchanged
  HANDLE file = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    fail("can't create", path);
  }
  MappedFile result;
  // The mapping makes the file size bytes long, of zeros
  HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, DWORD(size >> 32), DWORD(size), nullptr);
  void *data = mapping == nullptr ? nullptr : MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, size);
  const DWORD error = GetLastError();
  const bool known = data != nullptr && identity(file, result._device, result._inode);
  if (mapping != nullptr) {
    CloseHandle(mapping); // the view keeps it
  }
  CloseHandle(file);
  if (!known) {
    if (data != nullptr) {
      UnmapViewOfFile(data);
    }
    removeFile(name);
    fail("can't map", path, error);
  }
  std::memset(data, 0, size);
  result._path = std::move(path);
  result._data = data;
  result._size = size;
  result._owner = true;
  return result;
}

MappedFile MappedFile::open(std::string path) {
  HANDLE file =
      CreateFileW(wide(path).c_str(), GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    fail("can't open", path);
  }
  MappedFile result;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
    const DWORD error = size.QuadPart <= 0 ? ERROR_INVALID_PARAMETER : GetLastError();
    CloseHandle(file);
    fail("can't map an empty file", path, error);
  }
  HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  void *data = mapping == nullptr ? nullptr : MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
  const DWORD error = GetLastError();
  const bool known = data != nullptr && identity(file, result._device, result._inode);
  if (mapping != nullptr) {
    CloseHandle(mapping);
  }
  CloseHandle(file);
  if (!known) {
    if (data != nullptr) {
      UnmapViewOfFile(data);
    }
    fail("can't map", path, error);
  }
  result._path = std::move(path);
  result._data = data;
  result._size = uint64_t(size.QuadPart);
  return result;
}

void MappedFile::rename(std::string path) {
  const std::wstring to = wide(path);
  HANDLE file =
      CreateFileW(wide(_path).c_str(), DELETE, ShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    fail("can't rename " + _path + " to", path);
  }
  // FILE_RENAME_INFO ends with the name: one buffer for both
  std::vector<std::byte> buffer(sizeof(FILE_RENAME_INFO) + to.size() * sizeof(wchar_t));
  auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
  info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
  info->FileNameLength = DWORD(to.size() * sizeof(wchar_t));
  std::memcpy(info->FileName, to.c_str(), (to.size() + 1) * sizeof(wchar_t));
  const bool renamed = SetFileInformationByHandle(file, RenameInfoEx, info, DWORD(buffer.size()));
  const DWORD error = GetLastError();
  CloseHandle(file);
  if (!renamed) {
    fail("can't rename " + _path + " to", path, error);
  }
  _path = std::move(path);
}

bool MappedFile::atPath() const {
  if (_data == nullptr) {
    return false;
  }
  HANDLE file = CreateFileW(wide(_path).c_str(), FILE_READ_ATTRIBUTES, ShareAll, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  uint64_t device = 0, index = 0;
  const bool same = identity(file, device, index) && device == _device && index == _inode;
  CloseHandle(file);
  return same;
}

void MappedFile::close() {
  if (_data != nullptr) {
    UnmapViewOfFile(_data);
    _data = nullptr;
    if (_owner) {
      removeFile(wide(_path));
    }
  }
  _owner = false;
  _size = 0;
}

#else

namespace {

[[noreturn]] void fail(const std::string &what, const std::string &path) {
  throw std::system_error(errno, std::generic_category(), what + " " + path);
}

} // namespace

MappedFile MappedFile::create(std::string path, uint64_t size) {
  if (size == 0) {
    throw std::system_error(EINVAL, std::generic_category(), "empty mapped file " + path);
  }
  ::unlink(path.c_str()); // a reader that still maps the old file keeps it, unchanged
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    fail("can't create", path);
  }
  struct stat status{};
  if (::ftruncate(fd, off_t(size)) != 0 || ::fstat(fd, &status) != 0) {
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
  file._device = uint64_t(status.st_dev);
  file._inode = uint64_t(status.st_ino);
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
  file._device = uint64_t(status.st_dev);
  file._inode = uint64_t(status.st_ino);
  return file;
}

void MappedFile::rename(std::string path) {
  if (::rename(_path.c_str(), path.c_str()) != 0) {
    fail("can't rename " + _path + " to", path);
  }
  _path = std::move(path);
}

bool MappedFile::atPath() const {
  struct stat status{};
  return _data != nullptr && ::stat(_path.c_str(), &status) == 0 && uint64_t(status.st_dev) == _device &&
         uint64_t(status.st_ino) == _inode;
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

#endif

} // namespace native::util
