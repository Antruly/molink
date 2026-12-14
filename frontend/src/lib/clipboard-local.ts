/// Where the page can reach the *local* core's clipboard staging APIs.
///
/// `localMode` is the server's answer to "did this request arrive over
/// loopback?" (`/api/state`). A remote browser opening
/// `http://192.168.2.20:28418` is therefore never allowed to write this
/// machine's clipboard, no matter what origin it claims.
export type ClipboardFilesMode =
  /// Same machine: stage the files and apply them to the local clipboard.
  | 'auto'
  /// Same machine but the user has not opted into automatic staging; the
  /// files panel offers manual downloads as before.
  | 'manual'
  /// A remote page: tell the user to open the session in the local app.
  | 'local-app'

const LOCAL_DEV_ORIGINS = new Set([
  'http://localhost:1420',
  'http://127.0.0.1:1420',
])

export function normalizeOrigin(origin: string): string {
  try {
    return new URL(origin).origin
  } catch {
    return origin.replace(/\/+$/, '')
  }
}

/// The core has to be the machine's own (loopback peer) *and* the page has to
/// be served by it. The Vite dev server is the one explicit exception: the
/// core's CORS allow-list already admits those two origins.
export function isLocalCorePage(
  localMode: boolean,
  pageOrigin: string,
  coreOrigin: string,
): boolean {
  if (!localMode) return false
  const page = normalizeOrigin(pageOrigin)
  return page === normalizeOrigin(coreOrigin) ||
    LOCAL_DEV_ORIGINS.has(page)
}

export function clipboardFilesMode(
  localMode: boolean,
  pageOrigin: string,
  coreOrigin: string,
  autoEnabled: boolean,
): ClipboardFilesMode {
  if (!isLocalCorePage(localMode, pageOrigin, coreOrigin)) return 'local-app'
  return autoEnabled ? 'auto' : 'manual'
}

/// True when a clipboard file is worth staging automatically.
///
/// A zero-byte regular file is a real file (`.gitkeep`, an empty log, a
/// placeholder config) and has to travel like any other. Only a directory has
/// no bytes at all, and the host marks those with `is_dir` — the size alone
/// cannot tell the two apart, which is why an empty file used to be dropped.
/// The size still has to be a safe integer because it is the progress total.
export function stageableClipboardFile(file: {
  size?: unknown
  is_dir?: unknown
}): boolean {
  if (file.is_dir === true) return false
  return typeof file.size === 'number' && Number.isSafeInteger(file.size) &&
    file.size >= 0
}

/// The local selection as it should reach the remote clipboard: everything
/// that has a real file behind it, minus the entries this core just staged
/// from the remote (offering those back would make the two directions
/// ping-pong). Directories are skipped by `stageableClipboardFile`.
export function syncableClipboardFiles<
  T extends { size?: unknown; is_dir?: unknown; echo?: unknown },
>(files: readonly T[]): T[] {
  return files.filter(
    (file) => file.echo !== true && stageableClipboardFile(file),
  )
}
