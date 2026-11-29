#pragma once

// Self-update: GitHub release check, download, digest verification and the
// platform-specific install step. The pure decisions live in update_logic.h;
// this class owns the worker thread, the state machine and the OS calls.

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "update_logic.h"

namespace molink {

enum class update_phase {
  idle,
  checking,
  downloading,
  verifying,
  installing,
  needs_restart,
  needs_privilege,
  done,
  error,
};

inline const char* update_phase_name(update_phase phase) {
  switch (phase) {
    case update_phase::idle:
      return "idle";
    case update_phase::checking:
      return "checking";
    case update_phase::downloading:
      return "downloading";
    case update_phase::verifying:
      return "verifying";
    case update_phase::installing:
      return "installing";
    case update_phase::needs_restart:
      return "needs_restart";
    case update_phase::needs_privilege:
      return "needs_privilege";
    case update_phase::done:
      return "done";
    case update_phase::error:
      return "error";
  }
  return "idle";
}

/// The phases an update may move through. Exposed (inline) so the state
/// machine can be tested without linking the network/OS half.
inline bool transition_allowed(update_phase from, update_phase to) {
  if (from == to) return true;
  // A failure can interrupt any step, and a new check starts from idle.
  if (to == update_phase::error || to == update_phase::needs_privilege ||
      to == update_phase::idle) {
    return true;
  }
  switch (from) {
    case update_phase::idle:
      return to == update_phase::checking || to == update_phase::downloading;
    case update_phase::checking:
      return to == update_phase::downloading;
    case update_phase::downloading:
      return to == update_phase::verifying || to == update_phase::installing;
    case update_phase::verifying:
      return to == update_phase::installing;
    case update_phase::installing:
      return to == update_phase::done || to == update_phase::needs_restart;
    case update_phase::needs_restart:
      return to == update_phase::done || to == update_phase::installing;
    case update_phase::needs_privilege:
      return to == update_phase::checking || to == update_phase::downloading;
    case update_phase::done:
      return to == update_phase::checking || to == update_phase::downloading;
    case update_phase::error:
      return to == update_phase::checking || to == update_phase::downloading;
  }
  return false;
}

struct update_snapshot {
  update_phase phase = update_phase::idle;
  std::string current;
  std::string latest;
  bool update_available = false;
  int asset_index = -1;
  update::asset asset;
  std::uint64_t bytes = 0;
  std::uint64_t total_bytes = 0;
  /// 0..1; stays 0 when the total is unknown.
  double progress = 0.0;
  std::string form;
  /// Stable machine-readable reason: network, parse, no_asset, checksum,
  /// privilege, download, install, unsupported, busy, none.
  std::string error_code;
  std::string message;
  /// Installer exit code when one was run; 0 otherwise.
  int exit_code = 0;
};

/// What apply() should do after the files are installed.
enum class update_result {
  ok = 0,
  up_to_date = 2,
  checksum = 3,
  privilege = 4,
  network = 5,
  failed = 1,
  unsupported = 1,
  busy = 1,
};

struct update_settings {
  std::string current_version;
  update::runtime_environment env;
  /// /proc/self/exe or GetModuleFileNameW.
  std::string core_path;
  /// $APPIMAGE when the core runs inside one.
  std::string appimage_path;
  long parent_pid = 0;
  /// False when an explicit `--asset=<name>` was given: the caller named the
  /// artifact, so an unrecognised install form must not block the download
  /// (the install step will still report it cannot run).
  bool require_form_asset = true;
  /// Called after a successful install when a restart was requested. It should
  /// launch the new build and arrange for this process to exit; for an
  /// AppImage the service execs the image itself before calling it.
  std::function<void()> request_exit;
};

class update_service {
 public:
  explicit update_service(update_settings settings);

  /// Fills runtime_environment from the running process (platform, arch,
  /// AppImage/deb/rpm/portable detection). Exposed for the CLI and tests.
  static update::runtime_environment detect_environment(long parent_pid,
                                                        std::string* core_path);

  update_snapshot snapshot() const;

  /// Worker-thread entry points. The API starts these and polls snapshot();
  /// the CLI calls the blocking variants directly.
  void start_check();
  void start_apply(int asset_index, bool restart);

  update_result check_blocking();
  update_result apply_blocking(int asset_index, bool restart);

  /// True while a check or apply is in flight.
  bool busy() const { return busy_.load(); }

  /// Copied state changes for the /ws/update relay. The callback runs on the
  /// worker thread; callers must marshal it back to their loop.
  using listener = std::function<void(const update_snapshot&)>;
  int subscribe(listener callback);
  void unsubscribe(int id);

  const std::string& temp_directory() const { return temp_directory_; }
  /// Index of an asset by exact file name in the last release check, or -1.
  int asset_index_by_name(const std::string& name) const;
  /// The assets from the last successful release check.
  std::vector<update::asset> available_assets() const;
  /// The release feed the service talks to, overridable for a local mirror or
  /// a test server.
  static std::string release_api_url();
  static void set_release_api_url_for_tests(const std::string& url);

 private:
  update_result check_locked(bool settle = true);
  update_result apply_locked(int asset_index, bool restart);
  void publish(const update_snapshot& state);
  void set_phase(update_phase phase, const std::string& error_code = {},
                 const std::string& message = {});
  void set_progress(std::uint64_t bytes, std::uint64_t total);
  bool download(const update::asset& asset, const std::string& destination,
                std::string& error_code, std::string& error);
  update_result install(const update::asset& asset,
                        const std::string& downloaded, bool restart);

  update_settings settings_;
  mutable std::mutex mutex_;
  update_snapshot state_;
  std::vector<update::asset> assets_;
  std::map<int, listener> listeners_;
  int next_listener_ = 1;
  std::atomic<bool> busy_{false};
  std::string temp_directory_;
  std::string downloaded_path_;
  bool restart_requested_ = false;
};

}  // namespace molink
