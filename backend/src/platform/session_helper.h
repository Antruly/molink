#pragma once

#include <string>

/// The optional privilege helper that lets the host show the lock screen and
/// UAC prompts, and who is allowed to start or stop it.
///
/// Windows ships a LocalSystem service next to the core and the core owns its
/// lifetime: it starts the helper when the user asked for it and stops it on
/// exit, so a stale helper never keeps capturing after the app is gone. The
/// other platforms have no such helper -- Linux runs the desktop shell as a
/// systemd user unit that the user manager starts and stops, so a core that
/// also started it would spawn a second instance, and macOS keeps no separate
/// privilege boundary here at all.
namespace molink::platform {

/// One step the core can take to bring the helper in line with the setting.
enum class session_helper_action {
  none,   ///< this platform owns no helper
  start,  ///< launch the helper
  stop,   ///< stop the helper
};

/// Pure rule behind sync_session_helper(): only an owner acts, and the action
/// follows the user's preference. Split out so both answers are asserted on
/// every host instead of only on the one that has a helper.
session_helper_action session_helper_step(bool owns, bool desired);

/// True when this process starts and stops the helper itself.
bool owns_session_helper();

/// Brings the helper in line with @p desired. Silent no-op when this platform
/// owns no helper; @p error is filled only by a failed start or stop and is
/// left untouched otherwise.
void sync_session_helper(bool desired, std::string* error);

/// Stops the helper when this process owns it. Everywhere else this is a
/// no-op: stopping the systemd user unit would take the desktop shell down
/// with it, and the user manager is the one that decides when it ends.
void release_session_helper(std::string* error);

}  // namespace molink::platform
