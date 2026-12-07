#pragma once

#include <string>

/// Process-level questions the host asks its OS: "is that pid still there" and
/// "show this URL to the user". Both are one syscall family per platform and
/// neither carries host policy, so they live in the platform layer instead of
/// the entry point, which then has no #ifdef for them.
namespace molink::platform {

/// True when a process with this OS pid exists.
///
/// The probe never delivers anything: POSIX uses signal 0, whose only effect is
/// the kernel's existence and permission check (EPERM still means "alive"), and
/// Windows opens the pid with PROCESS_QUERY_LIMITED_INFORMATION to read its exit
/// code. Ids that cannot name a process (zero, negative, already reaped) answer
/// false, so a caller can treat the answer as "worth showing in the UI".
bool process_alive(long pid);

/// Hand @p url to the user's default browser. Returns immediately; the launch
/// itself runs detached and its failure is not reported (the user may have no
/// browser installed, which is not a host error).
///
/// Windows uses ShellExecuteA, macOS `open`, Linux `xdg-open`.
void open_url(const std::string& url);

}  // namespace molink::platform
