#pragma once

#include <string>
#include <vector>

// Filesystem facts the C++ standard library does not report. The file panel
// shows a hidden/system marker and warns before entering a junction, and both
// were written as `#if defined(_WIN32)` blocks inside the listing code. Keeping
// the per-OS answer here means the enumeration itself stays platform-neutral
// (and testable on Linux) while Win32 attributes are read in one place.

namespace molink::platform {

/// Extra attributes the OS attaches to a file. POSIX has none of them — a
/// leading dot is the only "hidden" convention — so `valid` stays false there
/// and callers keep the name-based flags they already computed.
struct file_attributes {
  bool hidden = false;
  bool system = false;
  /// Junction, mount point or other reparse point (FILE_ATTRIBUTE_REPARSE_POINT).
  bool reparse = false;
  bool valid = false;
};

/// Read the native attributes of @p utf8_path. Returns `valid = false` when the
/// OS has no such attributes or the path cannot be queried; every flag is then
/// false, so a caller never loses the entry over a metadata failure.
file_attributes read_file_attributes(const std::string& utf8_path);

/// The markers a listing row shows, derived from the entry name, whether
/// std::filesystem reported a symlink, and the OS attributes above.
///
/// Pure so the Windows rules (dotfile OR FILE_ATTRIBUTE_HIDDEN, system bit,
/// reparse point counted as a link) can be asserted on every host. A dotfile is
/// hidden everywhere; `valid = false` leaves the name/symlink answer untouched.
struct file_flags {
  bool hidden = false;
  bool system = false;
  bool link = false;
};

file_flags merge_file_flags(const std::string& name, bool symlink,
                            const file_attributes& attributes);

/// One volume the OS enumerates, with its Win32 drive class.
///
/// The class numbers are the `DRIVE_*` values (2 removable, 3 fixed, 4 remote,
/// 5 CD-ROM, 6 RAM disk) so the pure volume-to-panel-root mapping keeps its
/// existing tests; non-Windows hosts never enumerate and the caller uses its
/// own single root instead.
struct volume {
  /// 'A'..'Z'; the drive root is "<letter>:\\".
  char letter = 0;
  /// `DRIVE_*` value, or 0 when the OS could not classify it.
  int kind = 0;
};

/// Volumes this OS exposes. Windows walks GetLogicalDrives (which includes
/// mapped network drives); every other platform returns an empty list because
/// it has one root ("/") rather than a drive table.
std::vector<volume> logical_volumes();

/// True when this process may create files in the existing directory @p
/// utf8_path. POSIX answers through `access(W_OK)`, which honours ACLs and a
/// read-only mount; on Windows `_waccess` is the same check for the wide path,
/// because file attributes alone cannot tell read-only from writable. A path
/// that does not exist answers false.
bool directory_writable(const std::string& utf8_path);

}  // namespace molink::platform
