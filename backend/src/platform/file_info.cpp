#include "platform/file_info.h"

#include <filesystem>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "util.h"

namespace molink::platform {
namespace {

namespace fs = std::filesystem;

}  // namespace

file_attributes read_file_attributes(const std::string& utf8_path) {
  file_attributes out;
#if defined(_WIN32)
  // GetFileAttributesW takes the wide form of the path: the UTF-8 -> wide
  // conversion is what keeps a zh-CN file name from being read as CP_ACP.
  const fs::path path = path_from_utf8(utf8_path);
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return out;
  out.valid = true;
  out.hidden = (attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
  out.system = (attributes & FILE_ATTRIBUTE_SYSTEM) != 0;
  out.reparse = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
  // POSIX keeps no hidden/system bits; the leading dot handled below is the
  // whole convention. Touch the argument so the unused-parameter warning does
  // not fire on a build that treats warnings as errors.
  (void)utf8_path;
#endif
  return out;
}

std::vector<volume> logical_volumes() {
  std::vector<volume> out;
#if defined(_WIN32)
  const DWORD mask = GetLogicalDrives();
  for (int index = 0; index < 26; ++index) {
    if ((mask & (1u << index)) == 0) continue;
    wchar_t drive[4] = {static_cast<wchar_t>(L'A' + index), L':', L'\\', 0};
    volume item;
    item.letter = static_cast<char>('A' + index);
    item.kind = static_cast<int>(GetDriveTypeW(drive));
    out.push_back(item);
  }
#endif
  return out;
}

file_flags merge_file_flags(const std::string& name, bool symlink,
                            const file_attributes& attributes) {
  file_flags out;
  out.hidden = !name.empty() && name.front() == '.';
  out.link = symlink;
  if (attributes.valid) {
    out.hidden = out.hidden || attributes.hidden;
    out.system = attributes.system;
    // A junction is "enterable but do not descend" in the same way a symlink
    // is, so it shares the flag.
    out.link = out.link || attributes.reparse;
  }
  return out;
}

bool directory_writable(const std::string& utf8_path) {
  const fs::path path = path_from_utf8(utf8_path);
#if defined(_WIN32)
  return _waccess(path.c_str(), 2) == 0;
#else
  return ::access(path.c_str(), W_OK) == 0;
#endif
}

}  // namespace molink::platform
