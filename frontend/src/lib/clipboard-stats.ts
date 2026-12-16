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
// The other direction — a copy made on this machine and offered to the viewers
// — is counted by `announced`, `announced_rich` and `announced_unrouted`. Those
// three fields arrived after the block itself, so they are reported separately:
// `outKnown` is false for a core that predates them, and the panel then hides
// the outgoing row instead of printing a zero that would read as "nothing was
// ever sent".
//
// An absent object means the core predates the counters; zeros mean a core
// that simply has not received a copy yet. The two must not collapse into the
// same "0", so an absent object returns null and the caller hides the row.
//
// Pictures are a third road (`images_*`): one virtual file over the pull
// channel, so a viewer that is connected but cannot pull receives nothing while
// every text total stays healthy. `imageKnown` is false for a core that
// predates those four fields, and the panel then hides the picture row instead
// of printing a zero that would read as "no picture was ever copied".

export interface HostClipboardCounts {
  available?: boolean
  backend?: string
  rich_text?: boolean
  disabled?: boolean
  /// What the backend reaches in this session, or why it is off, in the host's
  /// own words (same string `/healthz` reports as `services.clipboard_note`).
  note?: string
  applied?: number
  applied_rich?: number
  html_dropped_too_large?: number
  html_dropped_no_rich_text?: number
  announced?: number
  announced_rich?: number
  announced_unrouted?: number
  images_announced?: number
  images_with_text?: number
  images_unrouted?: number
  images_dropped_too_large?: number
}

export interface ClipboardVerdict {
  /// The host has no clipboard backend, or the user turned the channel off.
  off: boolean
  /// Why it is off, or what the backend reaches, in the host's own words;
  /// empty when the host gave no note (or predates the field).
  note: string
  /// The backend on this platform can publish `text/html` at all.
  richCapable: boolean
  applied: number
  rich: number
  /// Fragments that lost their formatting, split by the reason the host gave.
  large: number
  plain: number
  dropped: number
  /// This core reports the outgoing (host -> viewer) totals at all.
  outKnown: boolean
  /// Copies made here and offered to the viewers.
  announced: number
  /// The subset of `announced` that carried formatting.
  announcedRich: number
  /// The subset of `announced` that reached no viewer.
  announcedUnrouted: number
  /// This core reports the picture totals at all.
  imageKnown: boolean
  /// Pictures copied here and offered over the pull channel.
  images: number
  /// The subset of `images` that travelled with the copy's text.
  imagesWithText: number
  /// The subset of `images` that no viewer pulled.
  imagesUnrouted: number
  /// Pictures over the size cap; nothing was sent.
  imagesTooLarge: number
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
  const note = typeof clipboard.note === 'string' ? clipboard.note.trim() : ''
  return {
    off: clipboard.available === false || clipboard.disabled === true,
    note,
    richCapable: clipboard.rich_text === true,
    applied: count(clipboard.applied),
    rich: count(clipboard.applied_rich),
    large,
    plain,
    dropped: large + plain,
    outKnown:
      typeof clipboard.announced === 'number' &&
      Number.isFinite(clipboard.announced),
    announced: count(clipboard.announced),
    announcedRich: count(clipboard.announced_rich),
    announcedUnrouted: count(clipboard.announced_unrouted),
    imageKnown:
      typeof clipboard.images_announced === 'number' &&
      Number.isFinite(clipboard.images_announced),
    images: count(clipboard.images_announced),
    imagesWithText: count(clipboard.images_with_text),
    imagesUnrouted: count(clipboard.images_unrouted),
    imagesTooLarge: count(clipboard.images_dropped_too_large),
  }
}

/// What the home page's clipboard chip should say on hover, from the
/// `clipboard` block `/api/device` carries: the backend that owns the host
/// clipboard, or why sync is off. Null when the core does not report the block,
/// or reports nothing worth printing (an available host without a backend
/// name, an off host without a note) — the chip then stays a plain label
/// instead of an empty tooltip.
export function clipboardChipHint(
  clipboard: HostClipboardCounts | null | undefined,
): { kind: 'backend' | 'note'; value: string } | null {
  if (!clipboard) return null
  const backend =
    typeof clipboard.backend === 'string' ? clipboard.backend.trim() : ''
  const note = typeof clipboard.note === 'string' ? clipboard.note.trim() : ''
  if (clipboard.available === true) {
    // "none" is the host's placeholder for a missing backend, never a name.
    return backend === '' || backend === 'none'
      ? null
      : { kind: 'backend', value: backend }
  }
  return note === '' ? null : { kind: 'note', value: note }
}
