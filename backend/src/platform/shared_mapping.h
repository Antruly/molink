#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// The one piece of memory the core and the desktop shell share: the picture
// surface. Everything that differs between the OSes — where the backing file
// lives, how the view is created, how a 64-bit sequence becomes visible to the
// other process — is answered here, so surface/frame_surface.cpp carries no
// platform code at all.
//
// The backing file is created in the OS's shared-memory directory (/dev/shm
// when the kernel provides it, the per-user temp directory otherwise — which
// is also what macOS uses) under a caller-chosen leaf name, is owner-only on
// POSIX, and is removed together with the mapping.

namespace molink::platform {

class shared_mapping {
 public:
  shared_mapping() = default;
  ~shared_mapping();

  shared_mapping(const shared_mapping&) = delete;
  shared_mapping& operator=(const shared_mapping&) = delete;

  /// Creates (or truncates) @p leaf_name with exactly @p bytes bytes and maps
  /// it read/write. Returns false, leaving the object unmapped, when the OS
  /// refuses the directory, the file or the view; @p error then names the step
  /// that failed. Calling it again discards the previous mapping first.
  bool create(const std::string& leaf_name, std::size_t bytes,
              std::string& error);

  /// Unmaps the view and deletes the backing file. Safe to call repeatedly and
  /// from the destructor.
  void destroy();

  bool mapped() const { return data_ != nullptr; }
  void* data() const { return data_; }
  std::size_t size() const { return bytes_; }

  /// Absolute path of the backing file, for the shell to open. Empty once the
  /// mapping is gone.
  const std::string& path() const { return path_; }

 private:
  void unmap();

  void* data_ = nullptr;
  std::size_t bytes_ = 0;
  std::string path_;
#if defined(_WIN32)
  /// Wide spelling of `path`, so deletion never round-trips through the ANSI
  /// code page and mangles a Chinese user name in %TEMP%.
  std::wstring wide_path_;
#else
  int fd_ = -1;
#endif
};

/// Publishes @p value so that a reader in another process which observes it
/// also observes every store made before the call (release ordering).
///
/// A plain 64-bit store is not atomic on 32-bit x86: the shell could read a
/// torn sequence number and select the wrong double-buffer slot. Windows uses
/// InterlockedExchange64 (cmpxchg8b there); POSIX uses the compiler's release
/// store.
void store_release_u64(std::uint64_t* slot, std::uint64_t value);

/// Read half of store_release_u64 (acquire ordering).
std::uint64_t load_acquire_u64(const std::uint64_t* slot);

/// Compares two surface sequence numbers as the double-buffer parity does;
/// exposed so the reader side and the tests agree on the rule.
inline unsigned slot_parity(std::uint64_t sequence) {
  return static_cast<unsigned>(sequence & 1u);
}

}  // namespace molink::platform
