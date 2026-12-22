// One viewer's video rung as `/api/stats` reports it: the codec the host is
// encoding for that viewer and, once a rate window has closed, the bits per
// second it is receiving now. Kept out of the component so the labels and the
// "no reading yet" cases are testable without a DOM.

/// Bits per second as a short label. Zero and non-finite mean "nothing to
/// show", which is not the same as "0 kbps" for a live stream.
export function formatKbps(kbps: number): string {
  if (!Number.isFinite(kbps) || kbps <= 0) return '—'
  if (kbps >= 1000) return `${(kbps / 1000).toFixed(1)} Mbps`
  return `${Math.round(kbps)} kbps`
}

/// The codec byte the host reports, as the name people recognise. An unknown
/// or missing value renders as nothing: a core that predates the field, or a
/// viewer that has not received a stream frame yet, must not look broken.
export function streamCodecLabel(codec: string | undefined): string {
  switch ((codec ?? '').toLowerCase()) {
    case 'h264':
      return 'H.264'
    case 'vp8':
      return 'VP8'
    case 'vp9':
      return 'VP9'
    case 'av1':
      return 'AV1'
    default:
      return ''
  }
}

/// "H.264 · 8.2 Mbps" when both are known, just the codec while the first rate
/// window is still open, and an empty string when there is no stream at all.
export function streamSummary(
  codec: string | undefined,
  kbps: number | undefined,
): string {
  const label = streamCodecLabel(codec)
  if (!label) return ''
  if (kbps === undefined || !Number.isFinite(kbps) || kbps <= 0) return label
  return `${label} · ${formatKbps(kbps)}`
}

/// How long a viewer may go without reporting its own stats before the
/// session line marks it stale. The host still holds the connection, but the
/// fps and RTT beside it no longer describe a live picture.
export const VIEWER_STALE_MS = 6000

/// True when the host's last viewer report is older than the stale window.
/// A missing or non-finite age means the host never reported one, which is
/// "no viewer yet" rather than stale.
export function viewerStale(ageMs: number | undefined): boolean {
  return Number.isFinite(ageMs) && (ageMs as number) > VIEWER_STALE_MS
}

/// Time since an input event, short enough to sit in the session line. The
/// first few hundred milliseconds matter when a drag "feels frozen", so they
/// keep millisecond resolution.
export function inputAgo(ms: number): string {
  if (!Number.isFinite(ms) || ms < 0) return '0 ms'
  if (ms < 1000) return `${Math.round(ms)} ms`
  if (ms < 60000) return `${(ms / 1000).toFixed(1)} s`
  return `${Math.round(ms / 60000)} min`
}

/// How long the host process has been up, short enough to sit in the status
/// card: seconds while it is fresh, then minutes, hours and days at the unit
/// that is still moving. Negative and non-finite readings are a host that
/// could not tell, which reads as "0s" rather than a negative span.
export function uptimeSpan(ms: number): string {
  if (!Number.isFinite(ms) || ms <= 0) return '0s'
  const seconds = Math.max(0, Math.floor(ms / 1000))
  const days = Math.floor(seconds / 86400)
  const hours = Math.floor((seconds % 86400) / 3600)
  const minutes = Math.floor((seconds % 3600) / 60)
  if (days > 0) return `${days}d ${hours}h`
  if (hours > 0) return `${hours}h ${minutes}m`
  if (minutes > 0) return `${minutes}m ${seconds % 60}s`
  return `${seconds}s`
}

/// Host resident set, short enough to sit in the status card. Zero and
/// non-finite mean the platform could not report it, which is not the same as
/// an empty process, so they read as a dash rather than "0 MiB".
export function memorySize(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '—'
  const mib = bytes / (1024 * 1024)
  return mib >= 1024 ? `${(mib / 1024).toFixed(1)} GiB` : `${mib.toFixed(0)} MiB`
}

/// Wire bytes a session carried, short enough to sit in the session line.
/// Audio and a still screen are both small enough that MiB would round them
/// to zero, so KiB is the unit until it actually reaches a mebibyte. Zero and
/// non-finite mean "nothing sent yet", which is a dash and not "0 B".
export function trafficSize(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '—'
  if (bytes >= 1024 * 1024) {
    const mib = bytes / (1024 * 1024)
    return mib >= 1024 ? `${(mib / 1024).toFixed(1)} GiB` : `${mib.toFixed(0)} MiB`
  }
  if (bytes >= 1024) return `${Math.round(bytes / 1024)} KiB`
  return `${bytes} B`
}
