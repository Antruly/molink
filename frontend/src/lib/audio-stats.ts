// Loopback audio state as the stats card reads it off `/api/stats`.
//
// `available: false` means the host has no audio backend; the core also sends
// `note` with the reason (no sound server, no default output, or the device's
// sample format). A core that predates the note leaves it out, so an unavailable
// block still gets a row, just without a reason to show.
export interface HostAudioCounts {
  available?: boolean
  note?: string
}

export interface AudioVerdict {
  /// The host can record and serve audio.
  available: boolean
  /// The host cannot serve audio, whether or not it explains why.
  off: boolean
  /// Why the host has no audio, empty when an older core did not send one.
  note: string
}

/// Null when the core does not report the block at all.
export function audioVerdict(
  audio: HostAudioCounts | null | undefined,
): AudioVerdict | null {
  if (!audio) return null
  const available = audio.available === true
  const note = typeof audio.note === 'string' ? audio.note.trim() : ''
  return { available, off: !available, note }
}
