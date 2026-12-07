#pragma once

#include <string>
#include <vector>

/// Starting, waiting for and replacing child processes: the one part of the
/// updater that has no portable spelling. Windows builds a command line and
/// goes through CreateProcessW, POSIX forks and execs; the install flow above
/// this layer only knows "run this and tell me the exit code" and "start that
/// and leave it running", so the OS calls live here instead of inside
/// update_service.cpp.
namespace molink::platform {

/// Runs @p argv to completion and waits for it.
///
/// Returns the child's exit status, or -1 when the child could not be started
/// or waited for; @p error then carries the reason and is left untouched on
/// success. POSIX passes the vector straight to execvp(), so the program is
/// looked up on PATH. Windows joins the arguments into one quoted command line
/// and hands it to CreateProcessW with the current environment.
int run_and_wait(const std::vector<std::string>& argv, std::string* error);

/// Starts @p executable with @p args and returns without waiting for it.
///
/// The child gets its own session / process group so it survives this process
/// exiting, and on Windows the working directory follows the executable (an
/// installer expects to resolve its siblings). Returns false and fills
/// @p error only when the child could not be started: POSIX keeps a close-on
/// exec pipe open to the child so a failed exec is reported instead of being
/// mistaken for a successful launch that exits at once.
bool launch_detached(const std::string& executable,
                     const std::vector<std::string>& args,
                     std::string* error);

/// Starts the portable-update helper @p script without waiting for it.
///
/// The helper is a Windows batch file applied after the host exits, so Windows
/// runs it through `cmd.exe /c`. Every other host reports that portable builds
/// do not exist there instead of starting a `cmd.exe` that was never installed;
/// the caller surfaces that reason verbatim. Returns false and fills @p error
/// when the helper could not be started.
bool launch_update_helper(const std::string& script, std::string* error);

/// Replaces the current process image with @p executable (POSIX execv).
/// Only returns when the replacement failed, in which case the answer is
/// false and the caller keeps running into its own error path.
bool replace_process(const std::string& executable);

/// Base name of the executable behind @p pid, or an empty string when the pid
/// cannot be queried. The updater uses it to tell a native shell from a
/// browser-hosted one on Windows; Linux reads the kernel's thread name, and
/// other POSIX hosts answer empty because the updater only asks on Windows.
std::string parent_process_name(long pid);

}  // namespace molink::platform
