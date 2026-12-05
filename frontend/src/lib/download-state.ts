export interface DownloadProgress {
  size: number
  received: number
  eofSeen: boolean
  /// The viewer abandoned this transfer. Late chunks still in flight must not
  /// advance it (or complete it) after the cancel was sent.
  cancelled?: boolean
}

/// Marks a download as abandoned before its cancel reaches the host.
export function cancelDownload(progress: DownloadProgress): void {
  progress.cancelled = true
}

/// Why a chunk could not be accepted, for the `download.chunk-error` log.
export type ChunkRejectReason = 'cancelled' | 'closed' | 'order' | 'overflow'

/// Offers one chunk to the download's bookkeeping and reports *why* it was
/// refused: `cancelled` (abandoned, the transfer is already failing),
/// `closed` (the job stopped consuming bytes mid-cancel/finish), `order`
/// (the offset is not the contiguous receive point -- the wire delivered
/// data nobody asked for) or `overflow` (the host sent more than the
/// declared size). Null means the byte was counted.
export function acceptDownloadChunkReason(
  progress: DownloadProgress, offset: number, length: number,
): ChunkRejectReason | null {
  if (progress.cancelled === true) return 'cancelled'
  if (offset !== progress.received) return 'order'
  if (length <= 0) return 'order'
  if (length > progress.size - progress.received) return 'overflow'
  progress.received += length
  return null
}

/// Offers one chunk to the download's bookkeeping. True when the byte was
/// counted (the caller must store it); false when the transfer is cancelled
/// or the chunk is out of order, a duplicate, empty or oversized.
export function acceptDownloadChunk(
  progress: DownloadProgress, offset: number, length: number,
): boolean {
  return acceptDownloadChunkReason(progress, offset, length) === null
}

export function downloadComplete(progress: DownloadProgress): boolean {
  return progress.cancelled !== true && progress.eofSeen &&
    progress.received === progress.size
}

/// Where a download's bytes actually land. The three destinations have very
/// different failure and resume behaviour, so the job logs and the partial-byte
/// bookkeeping both key off this instead of guessing from a container name.
export type DownloadSink = 'fs' | 'blob' | 'chunk'

export function downloadSinkFor(
  target: { stagingFile: boolean; writable: boolean },
): DownloadSink {
  // `chunk` is the local core's /api/fs/write staging file, `fs` is a File
  // System Access writable, and `blob` is the in-memory Save button fallback.
  if (target.stagingFile) return 'chunk'
  if (target.writable) return 'fs'
  return 'blob'
}

export type EofOutcome = 'complete' | 'waiting' | 'incomplete'

/// The host sends `eof` on the control channel, and that channel is drained
/// before file bytes (see channel_scheduler). The final chunk can therefore
/// arrive *after* the end marker. Keep waiting through a short grace window
/// instead of throwing away a transfer that is already complete on the wire.
export function eofOutcome(
  progress: DownloadProgress,
  eofAt: number,
  now: number,
  graceMs: number,
): EofOutcome {
  if (downloadComplete(progress)) return 'complete'
  if (progress.cancelled === true) return 'incomplete'
  if (progress.eofSeen !== true) return 'waiting'
  return now - eofAt >= graceMs ? 'incomplete' : 'waiting'
}

/// The exact `download.start` detail string. Names come from the host, so
/// keep the log line bounded and strip control characters that would break a
/// one-line export.
export function downloadStartDetail(
  sink: DownloadSink,
  name: string,
  size: number,
): string {
  const clean = name
    // eslint-disable-next-line no-control-regex
    .replace(/[\u0000-\u001f\u007f]/g, '?')
    .slice(0, 80)
  return `mode=${sink} name=${clean} size=${size}`
}

/// The tiny slice of `localStorage` the resume bookkeeping needs. Keeping it
/// structural lets the tests use a Map and lets the panel pass a wrapper that
/// tolerates a disabled storage.
export interface OffsetStore {
  getItem(key: string): string | null
  setItem(key: string, value: string): void
  removeItem(key: string): void
}

/// Identity of one resumable download. The transfer id changes on every
/// reconnect, so the key is built from what survives: the host address, the
/// remote file's path (our file id), its size and mtime. A different file at
/// the same path gets a different key once it changes.
export function downloadResumeKey(
  host: string,
  fileId: string,
  size: number,
  mtime: number,
): string {
  return [
    'molink.download.v1',
    encodeURIComponent(host),
    encodeURIComponent(fileId),
    String(size),
    String(mtime),
  ].join('|')
}

function clampOffset(offset: number, size: number): number {
  if (!Number.isSafeInteger(offset) || offset < 0) return 0
  return offset > size ? size : offset
}

/// The exact `download.progress` detail string. Named like `download.start` so
/// the three events read as one series in an exported diagnostics log.
export function downloadProgressDetail(
  sink: DownloadSink,
  received: number,
  size: number,
): string {
  return `mode=${sink} bytes=${received} of ${size}`
}

/// The exact `download.chunk-error` detail string. `why` is one of the
/// panel's stable reason slugs (`cancelled`, `order`, `closed`), not a
/// localized message, so a log export from any locale groups identically.
export function downloadChunkErrorDetail(
  sink: DownloadSink,
  why: string,
  received: number,
  size: number,
  wrote: number,
): string {
  return `mode=${sink} reason=${why} bytes=${received} of ${size} wrote=${wrote}`
}

/// Records how many bytes of `key` are already on this machine. Zero is not
/// worth storing, so it clears the entry instead.
export function saveDownloadOffset(
  store: OffsetStore,
  key: string,
  offset: number,
  size: number,
): void {
  const value = clampOffset(offset, size)
  try {
    if (value <= 0 || value >= size) {
      store.removeItem(key)
      return
    }
    store.setItem(key, String(value))
  } catch {
    // Storage can be disabled (private mode, quota); the in-memory offset in
    // the active job still drives a reconnect.
  }
}

/// The saved offset for `key`, or 0 when there is none or it is not usable
/// for a file of `size` bytes.
export function loadDownloadOffset(
  store: OffsetStore,
  key: string,
  size: number,
): number {
  let raw: string | null = null
  try {
    raw = store.getItem(key)
  } catch {
    return 0
  }
  if (raw === null) return 0
  const value = Number(raw)
  if (!Number.isSafeInteger(value) || value <= 0 || value > size) return 0
  return value
}

export function clearDownloadOffset(store: OffsetStore, key: string): void {
  try {
    store.removeItem(key)
  } catch {
    // Nothing to clean up when storage is unavailable.
  }
}
