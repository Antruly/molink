#pragma once

// Private file writes for everything the host keeps next to the user:
// settings, the 2FA key, remote sessions, device identity and UI preferences.
// They all carry secrets or per-user state, so the rule is the same on every
// platform: write a temporary next to the target, make it owner-only before
// it is visible under the final name, and replace the target in one step so a
// crash or a full disk never leaves a half-written config behind.
//
// The rules are inline because every caller (and every test that links one of
// them) must get the identical behaviour without adding a source file, which
// keeps the small test targets free of new link dependencies.

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace molink::platform {

/// Best-effort owner-only permissions for a file that already exists.
///
/// POSIX chmods 0600, which is what the settings, key and session files need
/// after an in-place rewrite. Windows leaves the file alone: the per-user
/// configuration directory grants only that user and the SYSTEM service, and
/// changing an ACL there would break the service account reading it.
inline void restrict_to_owner(const std::string& path) {
#if !defined(_WIN32)
  ::chmod(path.c_str(), S_IRUSR | S_IWUSR);
#else
  (void)path;
#endif
}

/// Best-effort owner-only permissions for a directory that holds private
/// files.
///
/// POSIX chmods 0700: a cache directory created with the default umask is
/// `0755` (or `0775` on a user-private group), which still lets every local
/// account list what is inside and, on a shared group, create entries next to
/// the files. Windows leaves the directory alone for the same reason as
/// `restrict_to_owner`: `%APPDATA%` already excludes other users.
inline void restrict_directory_to_owner(const std::string& path) {
#if !defined(_WIN32)
  ::chmod(path.c_str(), S_IRWXU);
#else
  (void)path;
#endif
}

/// Move @p temporary onto @p target, replacing whatever is there.
///
/// POSIX rename is atomic and replaces the destination, so the target is never
/// missing and never half-written. Windows rename refuses to replace a file
/// another process still holds open (an editor, an indexer), so there the
/// destination is removed and the rename retried once; that keeps the
/// last-writer-wins behaviour every POSIX caller already relies on.
///
/// A failed replace leaves a reason in @p err and removes @p temporary so a
/// retry does not start from a stale file.
inline bool replace_private_file(const std::string& temporary,
                                 const std::string& target,
                                 std::string& err) {
  err.clear();
  std::error_code ec;
  std::filesystem::rename(temporary, target, ec);
#if defined(_WIN32)
  if (ec) {
    std::error_code remove_error;
    std::filesystem::remove(target, remove_error);
    ec.clear();
    std::filesystem::rename(temporary, target, ec);
  }
#endif
  if (ec) {
    err = "cannot replace " + target + ": " + ec.message();
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return false;
  }
  return true;
}

/// Replace @p path with @p content, readable only by the current user.
///
/// The bytes are written to `<path>.tmp` first; on POSIX that temporary is
/// chmod 0600 *before* the rename so the file is never world-readable, not
/// even for the instant between creation and replacement. On Windows there is
/// nothing to chmod: the file inherits the ACL of the per-user configuration
/// directory (%APPDATA%\moLink), which already excludes other users.
///
/// A missing parent directory is created. @p err receives a human-readable
/// reason when the write or the replace fails, and is cleared on success.
inline bool write_private_file(const std::string& path,
                               const std::string& content, std::string& err) {
  err.clear();
  const std::filesystem::path target(path);
  std::filesystem::path temporary = target;
  temporary += ".tmp";
  std::error_code ec;
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    ec.clear();
  }
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      err = "cannot write " + temporary.string();
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
      err = "cannot write " + temporary.string();
      std::error_code ignored;
      std::filesystem::remove(temporary, ignored);
      return false;
    }
  }
#if !defined(_WIN32)
  ::chmod(temporary.c_str(), S_IRUSR | S_IWUSR);
#endif
  if (!replace_private_file(temporary.string(), target.string(), err)) {
    return false;
  }
  restrict_to_owner(target.string());
  return true;
}

}  // namespace molink::platform
