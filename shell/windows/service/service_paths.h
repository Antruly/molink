// Service-name -> filesystem / named-object mapping.
//
// The Windows service and its helper used to hard-code %ProgramData%\moLink and
// the Global\moLink* objects. That made the full product ("moLinkSession") and
// the host-only product ("moLinkHost") overwrite each other's binaries, logs and
// supervisor mutex when both were installed. Everything is now derived from the
// service name, and this header keeps the derivation free of Win32 so it can be
// unit-tested on any host.
//
// Compatibility rule: the default service, "moLinkSession", keeps the exact
// paths and object names used before this isolation, so upgrading the full
// product does not orphan its data directory or race an already-running helper.
// Only other service names get the isolated locations.
//
// Backslashes are used literally because the result is a Windows path or a
// Windows kernel object name, even when this code is compiled on Linux for the
// unit tests.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace molink {
namespace service_paths {

/// The full product's service. Missing/empty names are treated as this one so
/// a manually started helper behaves like the pre-isolation helper.
inline constexpr wchar_t kDefaultServiceName[] = L"moLinkSession";

/// The full product keeps the historical web port. Any other service (the
/// host-only "moLinkHost") must not compete with it for 28418, so its core
/// starts on a port from this isolated block instead.
inline constexpr int kLegacyPort = 28418;
inline constexpr int kFirstIsolatedPort = 28419;
inline constexpr int kLastIsolatedPort = 28430;

struct paths {
  /// Service name this mapping was derived from (empty input -> default).
  std::wstring service_name;
  /// ProgramData root as passed in, without trailing separators.
  std::wstring program_data;
  /// %ProgramData%\moLink\service (legacy) or %ProgramData%\<SVC>\service.
  std::wstring data_dir;
  std::wstring service_log;
  std::wstring helper_log;
  std::wstring core_pid;
  std::wstring core_path_hint;
  /// Port the helper passed to the core it launched (`core.port`). The UI
  /// reads this instead of assuming 28418: the host-only product's core runs
  /// on an isolated port while the full product owns 28418.
  std::wstring core_port;
  /// Starting web port for this service (28418 for the full product, a
  /// stable port from the isolated block otherwise). The helper still probes
  /// forward from here when the port is already taken.
  int default_port = kLegacyPort;
  /// Global\<prefix>CoreSupervisor (mutex held by the helper).
  std::wstring supervisor_mutex;
  /// Global\<prefix>HelperStop / Global\<prefix>HelperDetach.
  std::wstring helper_stop_event;
  std::wstring helper_detach_event;
};

/// True when `service_name` must use the pre-isolation locations. Empty names
/// are the default service too: the helper's `--name` is optional.
bool is_legacy_service(std::wstring_view service_name);

/// The name inserted into Global\ object names: "moLink" for the legacy
/// service, otherwise the service name itself. The legacy prefix is what makes
/// `Global\moLinkCoreSupervisor` stay unchanged for moLinkSession while
/// moLinkHost gets `Global\moLinkHostCoreSupervisor`.
std::wstring object_prefix(std::wstring_view service_name);

/// `Global\<object_prefix(service_name)><suffix>`.
std::wstring global_object_name(std::wstring_view service_name,
                                std::wstring_view suffix);

/// Install-directory leaf of the *other* moLink product for `service_name`:
/// `moLinkHost` while this service is the full product, `moLink` otherwise.
///
/// molink-service.exe and molink-helper.exe are one build installed into both
/// product trees, so `platform::host_only_product()` is false inside the
/// host-only helper as well. Deriving the other leaf from that compile-time
/// flag therefore names the host-only directory while the caller *is*
/// host-only, and a core of the full product is not recognised as foreign
/// (field log: `core.adopt … path=C:\Program Files\moLink\molink-core.exe
/// own=0 other=0 action=spawn`). The service name is the only reliable
/// discriminator at runtime.
std::wstring other_product_leaf(std::wstring_view service_name);

/// True when `service_name` is the host-only product's service ("moLinkHost",
/// case-insensitive): the one product that runs beside the full product and
/// therefore needs its own secure-desktop and input pipes.
///
/// The service/helper binaries are one shared build, so the compile-time
/// `platform::host_only_product()` is false inside the host-only helper; the
/// service name is the only discriminator available at runtime (@see #560).
bool is_host_only_product(std::wstring_view service_name);

/// The default web port for `service_name`: 28418 for the legacy full
/// product, otherwise a stable port in [kFirstIsolatedPort,
/// kLastIsolatedPort]. The mapping is case-insensitive and deterministic, so
/// two installations of the same service always start at the same port.
int default_port_for(std::wstring_view service_name);

/// True when `file_name` is a file the service created inside its data
/// directory: molink-service.exe, molink-helper.exe, the runtime DLLs copied
/// next to them, install.log and the core.pid/core.path/core.port hints.
///
/// Uninstall uses this to clear the directory it owns without touching files a
/// user dropped there. It lives here (Win32-free) so the file set that install
/// writes and uninstall removes stays pinned by a host-independent unit test.
bool is_service_dir_artifact(std::wstring_view file_name);

/// Windows SCM error codes the install and uninstall paths have to name
/// without including <windows.h> (this header is unit-tested on Linux).
/// The values are the Win32 constants: ERROR_SERVICE_DOES_NOT_EXIST,
/// ERROR_SERVICE_EXISTS and ERROR_SERVICE_MARKED_FOR_DELETE.
inline constexpr unsigned long kErrorServiceDoesNotExist = 1060;
inline constexpr unsigned long kErrorServiceExists = 1071;
inline constexpr unsigned long kErrorServiceMarkedForDelete = 1072;

/// How long the service binary waits for the SCM to finish deleting the
/// previous instance before it gives up (about fifteen seconds at 250 ms).
///
/// Measured on Windows 10 19045: deleting a service that is still START_PENDING
/// leaves CreateService answering 1072 two seconds later, so a few hundred
/// milliseconds is not enough. The SCM's own stop timeout is 30 s, and the
/// product's service briefly refuses SERVICE_CONTROL_STOP during a session
/// hand-off, so the budget covers the common case without hanging a silent
/// install for the full timeout.
inline constexpr int kServiceDeleteRetryAttempts = 60;
inline constexpr int kServiceDeleteRetryDelayMs = 250;

/// True when the SCM still reserves the service name because a previous
/// uninstall (or the old version's service image) has not finished deleting
/// it. DeleteService only marks the service; the name is released once the
/// service process exits and every handle is closed. An upgrade installs
/// seconds after uninstalling, so CreateService can hit this even though the
/// delete is proceeding normally. Treating it as fatal leaves the upgrade
/// with files copied and no registered service (sc query answers 1060).
bool is_service_pending_delete(unsigned long error);

/// True when `core_path` is exactly `<directory>\molink-core.exe`.
///
/// This is a pure string comparison (case-insensitive, either slash accepted)
/// so the helper can decide whether a discovered core belongs to the service
/// that is about to adopt it without opening the process. It lives here, next
/// to the service-name mapping, so it can be unit-tested on any host.
bool is_core_path_in_dir(std::wstring_view core_path,
                         std::wstring_view directory);

/// Derive every path and object name. An empty `program_data` leaves the
/// path fields empty (callers must not fall back to a relative path) but the
/// Global\ object names are still filled in.
paths resolve(std::wstring_view program_data, std::wstring_view service_name);

}  // namespace service_paths
}  // namespace molink
