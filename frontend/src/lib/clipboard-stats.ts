// Viewer -> host clipboard results, read off `/api/stats`.
//
// The host counts three outcomes: copies written to its clipboard (`applied`),
// the subset that also published `text/html` (`applied_rich`), and fragments
// that arrived but could not be published with formatting while the plain text
// landed (`html_dropped_too_large` / `html_dropped_no_rich_text`). Keeping the
// arithmetic here means the panel prints the same three answers as the core's
// own log lines, and "the paste lost its formatting" is one glance instead of a
// log search.
//
// An absent object means the core predates the counters; zeros mean a core
// that simply has not received a copy yet. The two must not collapse into the
// same "0", so an absent object returns null and the caller hides the row.

export interface HostClipboardCounts {
  available?: boolean
  backend?: string
  rich_text?: boolean
  disabled?: boolean
  applied?: number
  applied_rich?: number
  html_dropped_too_large?: number
  html_dropped_no_rich_text?: number
}

export interface ClipboardVerdict {
  /// The host has no clipboard backend, or the user turned the channel off.
  off: boolean
  /// The backend on this platform can publish `text/html` at all.
  richCapable: boolean
  applied: number
  rich: number
  /// Fragments that lost their formatting, split by the reason the host gave.
  large: number
  plain: number
  dropped: number
}

function count(value: number | undefined): number {
  return typeof value === 'number' && Number.isFinite(value) && value > 0
    ? Math.floor(value)
    : 0
}

/// Null when the core does not report the block at all.
export function clipboardVerdict(
  clipboard: HostClipboardCounts | null | undefined,
): ClipboardVerdict | null {
  if (!clipboard) return null
  const large = count(clipboard.html_dropped_too_large)
  const plain = count(clipboard.html_dropped_no_rich_text)
  return {
    off: clipboard.available === false || clipboard.disabled === true,
    richCapable: clipboard.rich_text === true,
    applied: count(clipboard.applied),
    rich: count(clipboard.applied_rich),
    large,
    plain,
    dropped: large + plain,
  }
}
