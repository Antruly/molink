#pragma once

// Handles for the file-transfer staging step. Uploads are written to a
// `.part` file that must never clobber an existing file, and on Windows the
// call has to take the wide path so a Chinese profile directory stays intact.
// Both spellings live here instead of inside file_transfer.cpp.

#include <filesystem>

namespace molink::platform {

/// Creates @p path for writing and fails if it already exists.
///
/// Returns the OS handle, or -1 with `errno` holding the failing call's error
/// (`EEXIST` when the path is taken). POSIX opens with `O_EXCL` and mode 0600;
/// Windows opens with `_O_EXCL` and an explicit read/write descriptor, because
/// the process umask does not apply there.
int open_exclusive_write(const std::filesystem::path& path);

/// Closes a handle returned by open_exclusive_write().
void close_file_descriptor(int handle);

}  // namespace molink::platform
