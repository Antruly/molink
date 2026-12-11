// Wire protocol between molink-core's terminal service and
// molink-helper.exe on Windows.
//
// The helper already serves the `\\.\pipe\molink-secure` pipe for secure
// desktop capture and input. The terminal reuses that pipe instead of opening
// a second one: a `term-open` request upgrades the connection from the
// existing one-command/one-reply style into a byte-stream session.
//
// Only the constants live here, so the helper (which includes backend/src via
// the molink-diag target) and the core cannot drift apart. The helper runs as
// the service account, so it is the only process that can call
// WTSQueryUserToken and start the shell as the console user; the core merely
// forwards bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace molink {
namespace terminal_bridge {

/// The full product's secure-desktop pipe, shared with capture, input and the
/// terminal and unchanged since 0.9: an old core has to find a helper that was
/// upgraded underneath it.
inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\molink-secure";

/// The input-only pipe, same historical name rule as @ref kPipeName.
inline constexpr wchar_t kInputPipeName[] = L"\\\\.\\pipe\\molink-secure-input";

/// Suffix that scopes either pipe to the host-only product.
///
/// The two products install the same helper build side by side, and Windows
/// treats every `CreateNamedPipeW` of one name as another *instance of the same
/// pipe*: two helpers listening on one name take connections at random. A
/// helper that exits pokes its own pipes with `quit`, so a shared name let the
/// host-only helper's shutdown reach the full product's helper, which then read
/// `quit`, stopped its core with Ctrl+Break and took `moLinkSession` down with
/// it (#560). The full product keeps the historical name, host-only gets its
/// own.
inline constexpr wchar_t kHostOnlySuffix[] = L"-moLinkHost";

/// Secure-desktop pipe for the product built with @p host_only.
inline std::wstring pipe_name(bool host_only) {
  std::wstring name(kPipeName);
  if (host_only) name += kHostOnlySuffix;
  return name;
}

/// Input pipe for the product built with @p host_only.
inline std::wstring input_pipe_name(bool host_only) {
  std::wstring name(kInputPipeName);
  if (host_only) name += kHostOnlySuffix;
  return name;
}

/// Request line: "term-open <cols> <rows>[ <shell>]". Everything after the
/// two numbers (minus the single separating space) is the UTF-8 command line;
/// an empty command asks the helper for the user's %COMSPEC%.
inline constexpr char kOpenPrefix[] = "term-open";

/// Success reply (one message, then frames): "term-ok pid=<n> session=<n>
/// user=<rest of line>", failure reply: "term-error reason=<code>
/// message=<rest of line>".
inline constexpr char kOkPrefix[] = "term-ok ";
inline constexpr char kErrorPrefix[] = "term-error ";

/// Largest payload in one pipe message. Keeps a single frame well below the
/// core's 64 KiB read buffer and below the helper's 64 KiB command buffer.
inline constexpr std::size_t kMaxFramePayload = 32u * 1024u;

/// core -> helper frame kinds.
enum class to_helper : std::uint8_t {
  input = 0x01,
  resize = 0x02,
  close = 0x03,
};

/// helper -> core frame kinds.
enum class from_helper : std::uint8_t {
  output = 0x01,
  exit = 0x02,
};

/// Encoded sizes. Both are little-endian on Windows.
inline constexpr std::size_t kResizePayload = 4 + 4;  // u32 cols, u32 rows
inline constexpr std::size_t kExitPayload = 4;        // int32 exit code

}  // namespace terminal_bridge
}  // namespace molink
