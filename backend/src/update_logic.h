#pragma once

// Pure pieces of the self-updater: version comparison, GitHub release parsing,
// asset selection, digest parsing and the installer command lines.
//
// Nothing here touches the network, the filesystem or a process API. Those
// live in update_service.cpp, so the rules that decide *what* to download and
// *how* to install it can be tested on any host without libuvcpp or a release
// server.

#include <cstdint>
#include <string>
#include <vector>

namespace molink {
namespace update {

/// One release asset as the GitHub API describes it.
struct asset {
  std::string name;
  std::string url;
  /// bytes; 0 when the API omitted it.
  std::uint64_t size = 0;
  /// `sha256:<hex>` when GitHub published a digest, otherwise empty.
  std::string digest;
  /// GitHub API asset endpoint (`assets[].url`). It answers
  /// `Accept: application/octet-stream` with a redirect straight to the CDN,
  /// so the download never has to reach github.com itself.
  std::string api_url;
};

/// How this core was installed. The updater must replace the same artifact the
/// user is running, not "something for Linux".
// `linux` is a predefined macro on GCC, so the enumerators carry a suffix.
enum class platform_kind {
  linux_os,
  windows_os,
  macos_os,
  android_os,
  unknown,
};

enum class install_form {
  unknown,
  appimage,
  deb,
  rpm,
  windows_setup,
  windows_portable,
  android_apk,
  macos_dmg,
};

/// Output of `--check-only`, and the source of truth for `GET state`.
struct check_result {
  bool ok = false;
  bool update_available = false;
  std::string current;
  std::string latest;
  int asset_index = -1;
  asset selected;
  /// One of: network, parse, no_asset, none.
  std::string error_code;
  std::string error;
};

/// What the running process can tell about its own installation. The
/// filesystem/probe code in update_service fills it in.
struct runtime_environment {
  platform_kind platform = platform_kind::unknown;
  /// x64, x86 or arm64.
  std::string arch = "x64";
  /// The Windows native Direct2D shell (moLink-native.exe) spawned this core.
  bool windows_native_shell = false;
  /// The executable lives in a writable directory rather than Program Files.
  bool windows_portable = false;
  bool appimage = false;
  bool deb = false;
  bool rpm = false;
  bool android = false;
  bool macos = false;
};

/// The URL the downloader should request: the API asset endpoint when the
/// release JSON published one, otherwise the browser download URL.
const std::string& download_url(const asset& item);

install_form detect_form(const runtime_environment& env);

/// -1, 0 or 1. Accepts a leading `v`, numeric dot components and an optional
/// `-prerelease` suffix (a pre-release sorts before the same release).
int compare_versions(const std::string& left, const std::string& right);

/// `v0.12.51` -> `0.12.51`.
std::string normalize_version(const std::string& tag);

bool is_newer(const std::string& candidate, const std::string& current);

/// Parses the releases/latest response. @p published_assets receives every
/// well-formed asset (name + url are required), @p tag the tag_name.
bool parse_release_json(const std::string& json, std::string& tag,
                        std::vector<asset>& published_assets,
                        std::string& error);

/// Index into @p assets of the artifact this installation should replace, or
/// -1. @p form comes from detect_form(); arch distinguishes Windows x86/x64;
/// @p windows_native_shell chooses moLink-native.exe's package over the
/// WebView2 shell's when both are published.
int select_asset(const std::vector<asset>& assets, install_form form,
                 const std::string& arch,
                 bool windows_native_shell = false);

/// True when a digest was published and it matches @p actual_sha256.
/// `sha256:<hex>` and a bare 64-char hex string are both accepted; anything
/// else (sha512, malformed) is a mismatch, never a pass.
bool digest_matches(const std::string& digest, const std::string& actual_sha256);

/// Command line that performs the install for @p form, or an empty vector for
/// forms the updater handles itself (AppImage rename, portable batch,
/// Android intent).
std::vector<std::string> installer_command(install_form form,
                                           const std::string& file);

/// pkexec's "the user dismissed the authentication dialog" exit codes.
bool is_privilege_cancel(int exit_code);

/// Contents of the helper batch that waits for @p pid (and @p parent_pid when
/// non-zero: the shell that owns the extracted portable tree) to exit, then
/// either expands @p downloaded into @p target_dir (zip) or runs it
/// (single-file portable launcher), and finally starts @p exe_name from
/// @p target_dir.
std::string portable_batch(long pid, const std::string& downloaded,
                           const std::string& target_dir,
                           const std::string& exe_name,
                           long parent_pid = 0);

/// Folder holding the running executable plus the shell that should be
/// relaunched, given the core path. Empty when it cannot be determined.
std::string restart_target(install_form form, const std::string& core_path,
                           const std::string& appimage_path,
                           bool windows_native_shell);

/// The name of the shell binary next to the core. @p windows must reflect the
/// target install form, not the host this code happens to be compiled on.
std::string shell_exe_name(bool windows, bool windows_native_shell);

}  // namespace update
}  // namespace molink
