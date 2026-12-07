#include "platform/shared_mapping.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace molink::platform {
namespace {

#if !defined(_WIN32)
/// Shared memory lives in /dev/shm where the kernel provides it (Linux); the
/// temp directory is the only POSIX place both Linux and macOS are guaranteed
/// to allow a file mapping, and macOS has no /dev/shm at all.
std::filesystem::path mapping_directory() {
  std::error_code ec;
  if (::access("/dev/shm", W_OK) == 0) return std::filesystem::path("/dev/shm");
  const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
  return ec ? std::filesystem::path("/tmp") : temp;
}

std::string errno_text(int value) {
  return value == 0 ? std::string("unknown error") : std::strerror(value);
}
#else
std::string wide_to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return std::string();
  std::string out(static_cast<std::size_t>(bytes), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                        static_cast<int>(text.size()), out.data(), bytes,
                        nullptr, nullptr);
  return out;
}

std::string last_error_text(DWORD code) {
  char buffer[256] = {0};
  const DWORD written = ::FormatMessageA(
      FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
      0, buffer, static_cast<DWORD>(sizeof(buffer)), nullptr);
  std::string text = written > 0 ? std::string(buffer, written) : std::string();
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' ||
                           text.back() == '.' || text.back() == ' ')) {
    text.pop_back();
  }
  return text.empty() ? ("error " + std::to_string(code)) : text;
}
#endif

}  // namespace

shared_mapping::~shared_mapping() { destroy(); }

bool shared_mapping::create(const std::string& leaf_name, std::size_t bytes,
                            std::string& error) {
  destroy();
  if (leaf_name.empty() || bytes == 0) {
    error = "shared mapping needs a name and a non-zero size";
    return false;
  }

#if defined(_WIN32)
  std::error_code ec;
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path(ec);
  if (ec) {
    error = "no temp directory: " + ec.message();
    return false;
  }
  const std::filesystem::path file = directory / leaf_name;
  wide_path_ = file.wstring();
  path_ = wide_to_utf8(wide_path_);
  // FILE_SHARE_READ lets the shell open the file while the core keeps
  // publishing into it.
  HANDLE handle = ::CreateFileW(wide_path_.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    error = "create " + path_ + " failed: " + last_error_text(::GetLastError());
    path_.clear();
    wide_path_.clear();
    return false;
  }
  LARGE_INTEGER size;
  size.QuadPart = static_cast<LONGLONG>(bytes);
  if (::SetFilePointerEx(handle, size, nullptr, FILE_BEGIN) == 0 ||
      ::SetEndOfFile(handle) == 0) {
    error = "size " + path_ + " failed: " + last_error_text(::GetLastError());
    ::CloseHandle(handle);
    ::DeleteFileW(wide_path_.c_str());
    path_.clear();
    wide_path_.clear();
    return false;
  }
  HANDLE mapping =
      ::CreateFileMappingW(handle, nullptr, PAGE_READWRITE, 0, 0, nullptr);
  ::CloseHandle(handle);
  if (mapping == nullptr) {
    error = "map " + path_ + " failed: " + last_error_text(::GetLastError());
    ::DeleteFileW(wide_path_.c_str());
    path_.clear();
    wide_path_.clear();
    return false;
  }
  data_ = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
  ::CloseHandle(mapping);
  if (data_ == nullptr) {
    error = "view " + path_ + " failed: " + last_error_text(::GetLastError());
    ::DeleteFileW(wide_path_.c_str());
    path_.clear();
    wide_path_.clear();
    return false;
  }
  bytes_ = bytes;
  return true;
#else
  const std::filesystem::path file = mapping_directory() / leaf_name;
  path_ = file.string();
  // A previous core may have left the file behind; unlinking first guarantees
  // the fresh 0600 mode applies even when the old file was world-readable.
  ::unlink(path_.c_str());
  fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd_ < 0) {
    error = "create " + path_ + " failed: " + errno_text(errno);
    path_.clear();
    return false;
  }
  if (::ftruncate(fd_, static_cast<off_t>(bytes)) != 0) {
    error = "size " + path_ + " failed: " + errno_text(errno);
    ::close(fd_);
    fd_ = -1;
    ::unlink(path_.c_str());
    path_.clear();
    return false;
  }
  void* view =
      ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
  if (view == MAP_FAILED) {
    error = "map " + path_ + " failed: " + errno_text(errno);
    ::close(fd_);
    fd_ = -1;
    ::unlink(path_.c_str());
    path_.clear();
    return false;
  }
  data_ = view;
  bytes_ = bytes;
  return true;
#endif
}

void shared_mapping::unmap() {
  if (data_ == nullptr) return;
#if defined(_WIN32)
  ::UnmapViewOfFile(data_);
#else
  ::munmap(data_, bytes_);
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
#endif
  data_ = nullptr;
  bytes_ = 0;
}

void shared_mapping::destroy() {
  unmap();
  if (!path_.empty()) {
#if defined(_WIN32)
    if (!wide_path_.empty()) ::DeleteFileW(wide_path_.c_str());
#else
    ::unlink(path_.c_str());
#endif
    path_.clear();
  }
#if defined(_WIN32)
  wide_path_.clear();
#endif
}

void store_release_u64(std::uint64_t* slot, std::uint64_t value) {
  if (slot == nullptr) return;
#if defined(_WIN32)
  ::MemoryBarrier();
  // 64-bit plain stores are not atomic on 32-bit x86: InterlockedExchange64
  // lowers to cmpxchg8b there and is a single store on 64-bit hosts.
  ::InterlockedExchange64(reinterpret_cast<volatile LONG64*>(slot),
                          static_cast<LONG64>(value));
#else
  __atomic_store_n(slot, value, __ATOMIC_RELEASE);
#endif
}

std::uint64_t load_acquire_u64(const std::uint64_t* slot) {
  if (slot == nullptr) return 0;
#if defined(_WIN32)
  return static_cast<std::uint64_t>(
      ::InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(
                                         const_cast<std::uint64_t*>(slot)),
                                     0, 0));
#else
  return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
#endif
}

}  // namespace molink::platform
