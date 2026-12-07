#pragma once

#include <cstdint>
#include <string>

// Facts about the host process that every OS answers differently. Each used to
// be a `#ifdef` inside the caller: the pid macro lived in both main.cpp and
// api.cpp, the session id inside util.cpp, the named-pipe conversation with the
// LocalSystem session helper sat in api.cpp next to the HTTP routes, and the
// virtual-file clipboard rule only existed as an `#if defined(_WIN32)` around
// two lambdas. Callers now ask platform:: and stay platform-neutral.

namespace molink::platform {

/// Process id as the OS reports it (GetCurrentProcessId on the Windows side is
/// the thread-safe variant; _getpid and getpid are equivalent here).
long process_id();

/// The OS session this process runs in. A core started by a service lives in
/// session 0 and cannot capture an interactive desktop, so a shell must not
/// adopt it: the session id is compared before an existing core is reused.
/// Platforms without Windows-style sessions answer 0, meaning "not
/// applicable", and their shells never compare it.
std::uint32_t process_session_id();

/// Send one command to the LocalSystem session helper and return its JSON
/// answer. Only Windows installs that helper, so every other platform answers
/// `{"ok":false,"available":false,"error":"windows_only"}` without side
/// effects; that is what the /api session routes already report.
std::string session_command(const std::string& command);

/// True when the clipboard backend publishes remote file lists as its own OS
/// object (an OLE data object on Windows) instead of handing real paths to the
/// shell. The API layer must then keep its apply/clear hooks side-effect free:
/// the backend owns the lifetime of the object, and there are no local paths
/// to mount or clear.
bool clipboard_virtual_files_owned_by_backend();

/// Machine name shown as the default device label. Windows answers
/// COMPUTERNAME, POSIX calls gethostname(); "moLink" when neither yields
/// anything usable. The caller persists and displays it as UTF-8.
std::string device_name();

/// Pure half of device_name(), so the fallback chain is assertable on every
/// host: @p computer_name is the raw COMPUTERNAME (nullptr where the variable
/// does not exist) and @p host_name the gethostname() answer (empty when the
/// call failed). Surrounding whitespace is trimmed, a whitespace-only value
/// counts as missing, and the result is never empty.
std::string device_name_from(const char* computer_name,
                             const std::string& host_name);

}  // namespace molink::platform
