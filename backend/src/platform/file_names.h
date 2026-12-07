#pragma once

// File-name comparison rules for the host filesystem. Windows folds case, and
// so does macOS on its default APFS/HFS+ volumes; Linux keeps names apart.
// Clipboard staging needs this when two transfers would land on the same name,
// and every other caller now asks here instead of carrying its own #ifdef.

#include <cstddef>
#include <string>

namespace molink::platform {

/// True when the host's default filesystems treat `A.txt` and `a.txt` as the
/// same file. Deliberately compile-time: a case-sensitive volume on
/// Windows/macOS is rare, and folding too much only renames a staged file
/// ("a (1).txt"), while folding too little can overwrite one silently.
inline bool file_names_case_insensitive() {
#if defined(_WIN32) || defined(__APPLE__)
  return true;
#else
  return false;
#endif
}

/// Compare two file names under an explicit rule, so callers and tests can ask
/// for either rule regardless of the build host.
///
/// Only ASCII letters fold. Non-ASCII names are compared byte for byte, which
/// matches the simple NTFS upcase table in that range and keeps UTF-8 names
/// stable across hosts instead of half-normalising them.
inline bool file_names_equal(const std::string& a, const std::string& b,
                             bool case_insensitive) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (case_insensitive) {
      if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
      if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    }
    if (ca != cb) return false;
  }
  return true;
}

/// Compare two names the way the host's default filesystem does.
inline bool file_names_equal(const std::string& a, const std::string& b) {
  return file_names_equal(a, b, file_names_case_insensitive());
}

}  // namespace molink::platform
