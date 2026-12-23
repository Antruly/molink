// Clipboard outbound and card rules that are not Win32.
//
// The Windows shell owns the OS clipboard calls (CF_UNICODETEXT / CF_HDROP,
// GetClipboardSequenceNumber) and the file I/O; this module holds the rules
// shared with the Web client so Linux unit tests can drive them:
//
//   - the polling gate (one-second sequence dedupe, stopped while the session
//     is disconnected or clipboard sync is off);
//   - the Web's outbound file mode: delayed-range offer when the host
//     advertised `clipboard_stream`, otherwise the eager upload + clipboard-set
//     fallback (whole selection capped at 256 MiB/file and 256 MiB total);
//   - the clipboard-files card model (valid rows, sorted names, byte total,
//     omitted count and nested-RDP badge).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "clipboard_files.h"

namespace molink::clipboard_out {

/// Web `MAX_CLIPBOARD_FILE_BYTES` / `MAX_DIRECT_TOTAL_BYTES`: the eager
/// fallback loads the whole selection into memory before uploading, so it is
/// capped lower than the delayed/stream path.
inline constexpr std::uint64_t eager_max_file_bytes = 256ull << 20;
inline constexpr std::uint64_t eager_max_total_bytes = 256ull << 20;

/// Web `ClipboardFileMode`, folded to the two paths this client implements.
/// `stream` is the delayed `clipboard-offer`/`fetch` range path; `eager` is
/// the old-host upload + `clipboard-set` path; `none` keeps the selection in
/// the files panel because it is over the eager cap.
enum class outbound_mode { stream, eager, none };

struct outbound_plan {
  outbound_mode mode = outbound_mode::none;
  std::vector<molink::clipboard_files::entry> files;
  /// Invalid metadata plus files past a limit, for the "N omitted" notice.
  std::size_t omitted = 0;
  std::uint64_t bytes = 0;
};

/// Chooses the outbound clipboard-file path. Delayed offers reuse
/// `plan_offer_entries` (8 files / 2 GiB total). A host that did not confirm
/// `clipboard_stream` gets the Web's eager fallback only when the whole valid
/// selection fits 256 MiB per file and 256 MiB in total; invalid entries are
/// counted in `omitted` and a selection over the eager cap returns `none`.
outbound_plan plan_outbound(
    bool host_stream,
    const std::vector<molink::clipboard_files::entry>& raw);

/// One-second clipboard poll gate.
///
/// Windows `WM_CLIPBOARDUPDATE` fires on every copy (including a repeat of
/// the same text), so the shell drives the event path too. `due()` is the
/// fallback poll: it checks at most once per interval, ignores an unchanged
/// `GetClipboardSequenceNumber()`, and returns false while the session is
/// disconnected or the clipboard switch is off (the next connected poll then
/// reads the current clipboard, matching the Web's poll on session start).
class poll_gate {
 public:
  explicit poll_gate(std::uint64_t interval_ms = 1000)
      : interval_ms_(interval_ms == 0 ? 1 : interval_ms) {}

  /// True when the shell should read and compare the local clipboard now.
  /// `sequence` is `GetClipboardSequenceNumber()` (0 means unavailable).
  bool due(std::uint64_t now_ms, bool enabled, bool connected,
           std::uint32_t sequence);

  /// Records the sequence handled by the event path so the next poll does
  /// not send the same change a second time.
  void mark_read(std::uint32_t sequence, std::uint64_t now_ms);

  /// Forgets the sequence/interval (used when the switch is turned back on
  /// so the current clipboard is picked up immediately).
  void reset();

  std::uint32_t last_sequence() const { return last_sequence_; }

 private:
  std::uint64_t interval_ms_;
  std::uint64_t last_poll_ms_ = 0;
  std::uint32_t last_sequence_ = 0;
  bool armed_ = false;
};

/// One row of the clipboard-files card shown in the file drawer.
struct offer_card_file {
  std::uint32_t id = 0;
  std::string name;
  std::uint64_t size = 0;
};

/// The card shown for the remote's `clipboard-sync.files` selection.
struct offer_card {
  std::vector<offer_card_file> files;
  std::uint64_t total_bytes = 0;
  std::size_t omitted = 0;
  bool nested_rdp = false;

  bool can_receive_all() const { return !files.empty(); }
  bool find(std::uint32_t id, offer_card_file* out) const;
};

/// Builds the card: drops entries without a valid id/name, sorts entries
/// case-insensitively by name (id breaks ties), and sums their bytes. Invalid
/// entries are added to `omitted` so the count matches what was announced.
offer_card build_offer_card(
    const std::vector<molink::clipboard_files::entry>& raw,
    std::size_t omitted, bool nested_rdp);

}  // namespace molink::clipboard_out
