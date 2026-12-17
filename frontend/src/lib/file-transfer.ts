/// Pure planning helpers for the two-pane file-transfer panel.
///
/// The panel deals in three different trees: the local one (a picked folder
/// handle or a `webkitdirectory` FileList), the remote one (one `listing`
/// answer at a time) and the selected subset that is about to move. Keeping
/// the path arithmetic here makes the same rules testable without a DOM and
/// keeps the React component to state management and protocol plumbing.

import type { OffsetStore } from './download-state'

/// Columns the file panel can sort by. Directories always stay ahead of
/// files, so the column only orders rows inside each of those two groups.
export type FileSortKey = 'name' | 'size' | 'mtime'
export type FileSortDirection = 'asc' | 'desc'

export interface FileSortSpec {
  key: FileSortKey
  direction: FileSortDirection
}

export const DEFAULT_FILE_SORT: FileSortSpec = { key: 'name', direction: 'asc' }

/// Case-insensitive, numeric-aware name order (`file2` before `file10`).
/// Ties on the collator (for example `A` and `a`) fall back to code points so
/// the order never depends on the incoming array order.
const fileListCollator = new Intl.Collator(undefined, {
  numeric: true,
  sensitivity: 'base',
})

export function compareFileNames(a: string, b: string): number {
  const collated = fileListCollator.compare(a, b)
  if (collated !== 0) return collated
  return a < b ? -1 : a > b ? 1 : 0
}

export interface SortableFileEntry {
  name: string
  dir: boolean
  size: number
  mtime?: number
}

/// Sort a listing for display. Directories always come first, regardless of
/// direction; inside each group the chosen column decides, and equal values
/// fall back to ascending name so refreshes never shuffle ties.
export function sortFileEntries<T extends SortableFileEntry>(
  entries: readonly T[],
  spec: FileSortSpec = DEFAULT_FILE_SORT,
): T[] {
  const sign = spec.direction === 'desc' ? -1 : 1
  return [...entries].sort((a, b) => {
    if (a.dir !== b.dir) return a.dir ? -1 : 1
    let order = 0
    if (spec.key === 'name') {
      order = compareFileNames(a.name, b.name) * sign
    } else if (spec.key === 'size') {
      order = (a.size - b.size) * sign
    } else {
      order = ((a.mtime ?? 0) - (b.mtime ?? 0)) * sign
    }
    if (order !== 0) return order
    return spec.key === 'name' ? 0 : compareFileNames(a.name, b.name)
  })
}

/// One click on a column header: same column flips the direction, another
/// column starts ascending.
export function toggleFileSort(
  current: FileSortSpec,
  key: FileSortKey,
): FileSortSpec {
  if (current.key === key) {
    return { key, direction: current.direction === 'asc' ? 'desc' : 'asc' }
  }
  return { key, direction: 'asc' }
}

export function fileSortStorageKey(pane: string): string {
  return `molink.files.sort.${pane}`
}

function isFileSortKey(value: string): value is FileSortKey {
  return value === 'name' || value === 'size' || value === 'mtime'
}

/// Parse the `key:direction` value remembered for a pane. Anything unknown
/// falls back to the default rather than leaving the list unsorted.
export function parseFileSort(raw: string | null | undefined): FileSortSpec {
  if (raw) {
    const [key, direction, extra] = raw.split(':')
    if (extra === undefined && isFileSortKey(key ?? '') &&
        (direction === 'asc' || direction === 'desc')) {
      return { key: key as FileSortKey, direction }
    }
  }
  return { ...DEFAULT_FILE_SORT }
}

export function loadFileSort(
  store: Pick<OffsetStore, 'getItem'>,
  pane: string,
): FileSortSpec {
  try {
    return parseFileSort(store.getItem(fileSortStorageKey(pane)))
  } catch {
    return { ...DEFAULT_FILE_SORT }
  }
}

export function saveFileSort(
  store: Pick<OffsetStore, 'setItem'>,
  pane: string,
  spec: FileSortSpec,
): void {
  try {
    store.setItem(fileSortStorageKey(pane), `${spec.key}:${spec.direction}`)
  } catch {
    // Storage can be disabled; sorting still works for this session.
  }
}

export interface TransferEntry {
  /// Path relative to the local source root, slash separated.
  path: string
  name: string
  dir: boolean
  size: number
}

export interface TransferSourceFile {
  path: string
  size: number
}

export interface UploadSelection {
  /// Path relative to the currently open local directory.
  path: string
  dir: boolean
}

/// Windows reserves these names in every folder, with or without a suffix.
/// Rejecting them here matches the host's check, so the panel can count them
/// as skipped instead of starting a transfer that will fail.
const RESERVED_NAMES = new Set([
  'CON', 'PRN', 'AUX', 'NUL',
  'COM1', 'COM2', 'COM3', 'COM4', 'COM5', 'COM6', 'COM7', 'COM8', 'COM9',
  'LPT1', 'LPT2', 'LPT3', 'LPT4', 'LPT5', 'LPT6', 'LPT7', 'LPT8', 'LPT9',
])

export function isReservedName(segment: string): boolean {
  const trimmed = segment.replace(/[ .]+$/g, '')
  if (trimmed === '') return false
  const stem = trimmed.split('.')[0]!.toUpperCase()
  return RESERVED_NAMES.has(stem)
}

/// Slash-separated, no leading `./`, no duplicate or trailing separators.
export function normalizeRelativePath(raw: string): string {
  return raw
    .replace(/\\/g, '/')
    .replace(/^(\.\/)+/, '')
    .replace(/\/+/g, '/')
    .replace(/\/+$/, '')
}

/// Lexically normalise a path that may be absolute, keeping its drive/UNC
/// prefix. `..` cannot climb above the root. Output always uses `/`; the host
/// accepts that on Windows too.
export function normalizeRemotePath(raw: string): string {
  const forward = raw.replace(/\\/g, '/')
  const drive = /^[A-Za-z]:/.exec(forward)?.[0] ?? ''
  const rest = drive === '' ? forward : forward.slice(2)
  const unc = rest.startsWith('//')
  const absolute = rest.startsWith('/')
  const parts: string[] = []
  for (const segment of rest.split('/')) {
    if (segment === '' || segment === '.') continue
    if (segment === '..') {
      if (parts.length > 0 && parts[parts.length - 1] !== '..') parts.pop()
      else if (!absolute && !unc) parts.push('..')
      continue
    }
    parts.push(segment)
  }
  const prefix = drive + (unc ? '//' : absolute ? '/' : '')
  const out = prefix + parts.join('/')
  return out === '' ? '.' : out
}

/// Which path grammar a string uses. The panel needs this before it offers to
/// make the other side "jump to the same path": a Windows host cannot open a
/// POSIX path and vice versa.
export type PathFlavor = 'windows' | 'posix' | 'unknown'

export function pathFlavor(path: string): PathFlavor {
  if (path === '') return 'unknown'
  if (/^[A-Za-z]:[\\/]/.test(path)) return 'windows'
  if (/^[\\/]{2}/.test(path)) return 'windows'
  if (path.includes('\\')) return 'windows'
  if (path.startsWith('/')) return 'posix'
  return 'unknown'
}

/// Joins a name onto a displayed folder path using that path's separator, so
/// a Windows host never receives a mixed `C:\Users/me` path.
export function joinPath(base: string, name: string): string {
  if (base === '') return name
  const separator = base.includes('\\') ? '\\' : '/'
  const trimmed = base.replace(/[\\/]+$/, '')
  if (trimmed === '') return separator + name
  return trimmed + separator + name
}

/// A listing row's absolute host path. A normal entry carries only a name --
/// after the clipboard-path change the host no longer includes absolute paths
/// in listings -- so the folder it was listed from supplies the rest. A volume
/// row in the roots view carries its own path. Never invent a name: an empty
/// result is a bug the caller should report, not a file called `unknown.bin`.
export function remoteEntryPath(
  folderPath: string,
  entry: { name: string; path?: string },
): string {
  const own = (entry.path ?? '').trim()
  if (own !== '') return own
  if (entry.name.trim() === '') return ''
  return joinPath(folderPath, entry.name)
}

/// The parent shown by the up button. A volume root (and a UNC share root)
/// has no parent, which the remote panel turns into its drive list.
export function parentPath(path: string): string {
  if (path === '') return ''
  const separator = path.includes('\\') ? '\\' : '/'
  const text = path.replace(/[\\/]+$/, '')
  if (text === '') return ''
  // UNC share root: \\server\share has no browsable parent.
  if (/^[\\/]{2}[^\\/]+[\\/][^\\/]+$/.test(text)) return ''
  const cut = Math.max(text.lastIndexOf('/'), text.lastIndexOf('\\'))
  if (cut < 0) return ''
  const parent = text.slice(0, cut)
  if (parent === '') return separator
  if (/^[A-Za-z]:$/.test(parent)) return parent + separator
  return parent
}

export interface PathCrumb {
  name: string
  path: string
}

/// Clickable breadcrumb prefixes. The volume/drive root is the first crumb;
/// the roots view itself (`''`) has no crumbs.
export function pathCrumbs(path: string): PathCrumb[] {
  if (path === '') return []
  const separator = path.includes('\\') ? '\\' : '/'
  const flavor = pathFlavor(path)
  if (flavor === 'windows' && /^[\\/]{2}/.test(path)) {
    const parts = path.split(/[\\/]+/).filter(Boolean)
    if (parts.length < 2) return []
    const out: PathCrumb[] = []
    let current = `\\\\${parts[0]}\\${parts[1]}`
    out.push({ name: current, path: current })
    for (let index = 2; index < parts.length; index += 1) {
      current += separator + parts[index]
      out.push({ name: parts[index]!, path: current })
    }
    return out
  }
  if (flavor === 'windows') {
    const drive = /^[A-Za-z]:/.exec(path)?.[0]
    if (!drive) return []
    const out: PathCrumb[] = [{ name: drive, path: drive + separator }]
    const parts = path.slice(2).split(/[\\/]+/).filter(Boolean)
    let current = drive + separator
    for (const part of parts) {
      current += part
      out.push({ name: part, path: current })
      current += separator
    }
    return out
  }
  if (path.startsWith('/')) {
    const out: PathCrumb[] = [{ name: '/', path: '/' }]
    const parts = path.split('/').filter(Boolean)
    let current = ''
    for (const part of parts) {
      current += '/' + part
      out.push({ name: part, path: current })
    }
    return out
  }
  return []
}

/// Joins a '/'-separated relative upload path onto a native absolute folder.
export function joinRelative(base: string, relative: string): string {
  const separator = base.includes('\\') ? '\\' : '/'
  const parts = relative.split(/[\\/]+/).filter(Boolean)
  if (parts.length === 0) return base
  return joinPath(base, parts.join(separator))
}


/// Resolve what the user typed into the remote path box.
///
/// Empty means the host's home. `~` / `~/x` are expanded against @p root, the
/// host's reported home; the host itself does not expand a tilde. Absolute
/// paths (POSIX, Windows drive or UNC) are normalised as-is; relative paths
/// and `.`/`..` are resolved against the currently displayed folder, which is
/// what a user expects when editing the path bar.
export function resolveRemotePath(
  text: string,
  base: string,
  root = '',
): string {
  const raw = text.trim()
  if (raw === '') return root
  const home = root.trim()
  if (raw === '~') return home
  if (raw.startsWith('~/') || raw.startsWith('~\\')) {
    const rest = raw.slice(2)
    const joined = home === '' ? rest : `${home}/${rest}`
    return normalizeRemotePath(joined)
  }
  const drive = /^[A-Za-z]:[\\/]/.test(raw)
  const unc = /^[\\/]{2}/.test(raw)
  const absolute = raw.startsWith('/') || drive || unc
  if (!absolute && base === '') return normalizeRemotePath(raw)
  return normalizeRemotePath(absolute ? raw : `${base}/${raw}`)
}

/// Whether a path may be sent to the host as an upload name. Absolute paths
/// (POSIX or UNC), Windows drive letters, traversal and reserved names are
/// refused, exactly like `file_transfer::parse_relative_path` on the host.
export function isSafeRelativePath(raw: string): boolean {
  const text = normalizeRelativePath(raw)
  if (text === '') return false
  if (text.startsWith('/')) return false
  if (/^[A-Za-z]:/.test(text)) return false
  return text
    .split('/')
    .every((segment) =>
      segment !== '' && segment !== '.' && segment !== '..' &&
      !isReservedName(segment))
}

/// Segments safe to write under a directory handle. Unlike an upload name,
/// a name read from the remote host is sanitized instead of rejected: the
/// data already exists on the other side and losing a character is better
/// than dropping the file. `..` and absolute prefixes never survive.
export function safeTargetSegments(
  raw: string,
  fallback: string,
): string[] {
  const out: string[] = []
  for (const part of raw.replace(/\\/g, '/').split('/')) {
    if (part === '' || part === '.' || part === '..') continue
    const cleaned = part
      // Control characters are what we are stripping.
      // eslint-disable-next-line no-control-regex
      .replace(/[\\/:*?"<>|\u0000-\u001f\u007f]/g, '_')
      .trim()
    if (cleaned === '' || cleaned === '.' || cleaned === '..') continue
    out.push(cleaned)
  }
  if (out.length === 0) out.push(fallback)
  return out
}

/// Immediate children of `current` in a flat local tree. Directories sort
/// before files; names are compared case-insensitively like the host listing.
export function localEntriesAt(
  files: TransferSourceFile[],
  dirs: string[],
  current: string,
): TransferEntry[] {
  const base = normalizeRelativePath(current)
  const prefix = base === '' ? '' : base + '/'
  const byName = new Map<string, TransferEntry>()
  const add = (path: string, dir: boolean, size: number) => {
    const text = normalizeRelativePath(path)
    if (!text.startsWith(prefix)) return
    const rest = text.slice(prefix.length)
    if (rest === '') return
    const cut = rest.indexOf('/')
    const name = cut === -1 ? rest : rest.slice(0, cut)
    if (name === '') return
    const entry = byName.get(name)
    if (entry) {
      if (cut !== -1 || dir) {
        entry.dir = true
        entry.size = 0
      } else {
        entry.size += size
      }
      return
    }
    byName.set(name, {
      path: prefix + name,
      name,
      dir: cut !== -1 || dir,
      size: cut !== -1 || dir ? 0 : size,
    })
  }
  for (const dir of dirs) add(dir, true, 0)
  for (const file of files) add(file.path, false, file.size)
  return [...byName.values()].sort((a, b) => {
    if (a.dir !== b.dir) return a.dir ? -1 : 1
    return compareFileNames(a.name, b.name)
  })
}

/// A drop's flat path list turned into the tree `buildUploadPlan` expects.
/// Dropping a folder keeps its name as the first segment (`photos/a.jpg`), so
/// the remote folder gets the same `photos/` tree. Several dropped roots are
/// selected individually; a top-level file is selected as a file.
export function droppedTree(paths: string[]): {
  dirs: string[]
  selection: UploadSelection[]
} {
  const dirs = new Set<string>()
  const tops = new Map<string, boolean>()
  for (const raw of paths) {
    const path = normalizeRelativePath(raw)
    if (path === '') continue
    const parts = path.split('/')
    for (let index = 1; index < parts.length; index += 1) {
      dirs.add(parts.slice(0, index).join('/'))
    }
    tops.set(parts[0]!, parts.length > 1 || tops.get(parts[0]!) === true)
  }
  return {
    dirs: [...dirs].sort(),
    selection: [...tops.entries()].map(([path, dir]) => ({ path, dir })),
  }
}

/// Where a drop on the session lands. The folder the panel is showing wins;
/// with no panel/listing yet, the last folder the user browsed is the only
/// sensible guess. An empty result means the page must ask once.
export function dropTarget(
  listingPath: string | null | undefined,
  remembered: string | null | undefined,
): string {
  const current = (listingPath ?? '').trim()
  if (current !== '') return current
  return (remembered ?? '').trim()
}

/// The plan for one "send over" action: the selected files plus every
/// selected folder expanded recursively, and the empty folders that have no
/// file to carry them. Paths are relative to the open local directory, which
/// is exactly what the host expects in `offer.name` and `mkdir.path`.
export function buildUploadPlan<T extends TransferSourceFile>(
  files: T[],
  dirs: string[],
  selection: UploadSelection[],
): { files: T[]; dirs: string[]; totalBytes: number; skipped: number } {
  const byPath = new Map<string, T>()
  for (const file of files) {
    const path = normalizeRelativePath(file.path)
    if (!isSafeRelativePath(path)) continue
    byPath.set(path, file)
  }
  const allDirs = new Set<string>()
  for (const dir of dirs) {
    const path = normalizeRelativePath(dir)
    if (isSafeRelativePath(path)) allDirs.add(path)
  }
  const chosenFiles = new Map<string, T>()
  const chosenDirs = new Set<string>()
  let skipped = 0
  for (const item of selection) {
    const path = normalizeRelativePath(item.path)
    if (path === '' || !isSafeRelativePath(path)) {
      skipped += 1
      continue
    }
    const isDir = item.dir || allDirs.has(path)
    if (isDir) {
      if (!allDirs.has(path)) allDirs.add(path)
      chosenDirs.add(path)
      for (const [filePath, file] of byPath) {
        if (filePath.startsWith(path + '/')) chosenFiles.set(filePath, file)
      }
      for (const dir of allDirs) {
        if (dir.startsWith(path + '/')) chosenDirs.add(dir)
      }
    } else if (byPath.has(path)) {
      chosenFiles.set(path, byPath.get(path)!)
    } else {
      skipped += 1
    }
  }
  // A folder that will contain a file is created by `offer` itself; only the
  // folders with nothing under them need an explicit `mkdir`.
  const emptyDirs = [...chosenDirs]
    .filter((dir) =>
      ![...chosenFiles.keys()].some((file) => file.startsWith(dir + '/')))
    .sort()
  // Return the normalized path: the host rejects `a//b`, and the selection
  // may have come from a hand-typed or drop-derived path.
  const outFiles = [...chosenFiles.entries()]
    .sort((a, b) => (a[0] < b[0] ? -1 : 1))
    .map(([path, file]) => ({ ...file, path }))
  return {
    files: outFiles,
    dirs: emptyDirs,
    totalBytes: outFiles.reduce((sum, file) => sum + file.size, 0),
    skipped,
  }
}

export type ChildStatus = 'queued' | 'running' | 'done' | 'error' | 'cancelled'

export interface ProgressChild {
  size: number
  progress: number
  status: ChildStatus
}

export interface AggregateProgress {
  totalFiles: number
  doneFiles: number
  failedFiles: number
  cancelledFiles: number
  totalBytes: number
  doneBytes: number
  percent: number
}

export function aggregateProgress(
  children: ProgressChild[],
): AggregateProgress {
  let doneFiles = 0
  let failedFiles = 0
  let cancelledFiles = 0
  let totalBytes = 0
  let doneBytes = 0
  for (const child of children) {
    totalBytes += child.size
    if (child.status === 'done') {
      doneFiles += 1
      doneBytes += child.size
    } else if (child.status === 'error') {
      failedFiles += 1
      doneBytes += Math.min(child.progress, child.size)
    } else if (child.status === 'cancelled') {
      cancelledFiles += 1
    } else {
      doneBytes += Math.min(child.progress, child.size)
    }
  }
  const percent =
    totalBytes === 0
      ? doneFiles + failedFiles + cancelledFiles === children.length &&
          children.length > 0
        ? 100
        : 0
      : Math.min(100, Math.round((doneBytes / totalBytes) * 100))
  return {
    totalFiles: children.length,
    doneFiles,
    failedFiles,
    cancelledFiles,
    totalBytes,
    doneBytes,
    percent,
  }
}

export type TaskStatus = 'queued' | 'running' | 'done' | 'error' | 'cancelled'

/// A task is finished when no child is still queued or running. Cancellation
/// wins over individual failures so a cancelled task does not look broken.
export function taskStatusFromChildren(
  children: ProgressChild[],
  cancelled: boolean,
): TaskStatus {
  if (children.some((child) =>
    child.status === 'queued' || child.status === 'running')) {
    return 'running'
  }
  if (cancelled || children.some((child) => child.status === 'cancelled')) {
    return 'cancelled'
  }
  if (children.some((child) => child.status === 'error')) return 'error'
  return 'done'
}

export type TransferBlock =
  | 'no-selection'
  | 'no-target'
  | 'no-source'
  | 'busy'
  | 'unsupported'

/// "Send over" needs a local selection, a picked local source and a remote
/// folder that has answered a listing.
export function uploadBlockReason(args: {
  selected: number
  remotePath: string
  hasSource: boolean
  busy: boolean
}): TransferBlock | null {
  if (args.busy) return 'busy'
  if (args.selected === 0) return 'no-selection'
  if (!args.hasSource) return 'no-source'
  if (args.remotePath.trim() === '') return 'no-target'
  return null
}

/// "Receive back" needs a remote selection and a writable local folder.
/// `mode` and `hasTarget` are optional so callers that only know the selection
/// (and the existing tests) keep the original behaviour; the panel passes
/// both, which is what disables the button in a files-only browser and when no
/// local folder handle has been picked yet.
export function downloadBlockReason(args: {
  selected: number
  busy: boolean
  mode?: DownloadMode
  hasTarget?: boolean
}): TransferBlock | null {
  if (args.busy) return 'busy'
  if (args.selected === 0) return 'no-selection'
  if (args.mode === 'files-only') return 'unsupported'
  if (args.hasTarget === false) return 'no-target'
  return null
}

/// A host that predates folder uploads / a custom destination answers an
/// unknown file action with an `error` frame instead of a `file` frame. The
/// client forwards those codes as a synthetic file error so the panel can warn
/// and keep sending the files it can.
export function isUnsupportedAction(
  code?: string | null,
  message?: string | null,
): boolean {
  if (code === 'bad_file_action' || code === 'bad_action' ||
      code === 'unknown_action') {
    return true
  }
  return /unknown (file )?action|unsupported (file )?action/i.test(
    message ?? '')
}

/// The host never overwrites an existing file: `unique_path` appends ` (1)`,
/// ` (2)` and so on. When a finished upload reports a different basename than
/// the one requested, return the name it was actually saved under so the UI
/// can say so instead of leaving the rename silent.
export function uploadConflictName(
  requestedPath: string,
  finalPath: string,
): string | null {
  const base = (value: string) =>
    value.replace(/\\/g, '/').replace(/\/+$/, '').split('/').pop() ?? ''
  const wanted = base(requestedPath)
  const saved = base(finalPath)
  if (wanted === '' || saved === '' || wanted === saved) return null
  return saved
}

/// The request token a host put on a reply. Old hosts omit the field, and a
/// JSON bridge may spell the absence as `null`; both mean "untagged" (answer
/// by FIFO order) rather than a token that can never match.
export function uploadReplyRequestToken(request: unknown): string {
  return typeof request === 'string' && request.trim() !== '' ? request : ''
}

/// Old hosts do not echo an upload's `request` token, so an untagged reply is
/// the best correlation available; a tagged reply for another flow on the
/// shared file channel (file panel, chat attachment, clipboard sync) must not
/// complete this offer.
export function uploadReplyMatchesRequest(
  message: { request?: string | null },
  request: string,
): boolean {
  const got = uploadReplyRequestToken(message.request)
  if (got === '') return true
  return got === uploadReplyRequestToken(request)
}

/// Readable reason for a host refusal. Action-shaped refusals (`offer` /
/// `complete` with `ok:false`) and `forbidden_path` carry the host's message;
/// if a message is missing, name the sandbox roots or return the caller's
/// fallback so the UI never shows an empty failure.
export function uploadRefusalReason(
  message: { action: string; message?: string; allowed_roots?: string[] },
  fallback: string,
): string {
  const why = (message.message ?? '').trim()
  if (message.action === 'forbidden_path') {
    const roots = (message.allowed_roots ?? []).filter((root) => root !== '')
    if (why !== '' && roots.length > 0) {
      return `${why}: ${roots.join(' · ')}`
    }
    if (why !== '') return why
    return roots.length > 0
      ? `${fallback}: ${roots.join(' · ')}`
      : fallback
  }
  return why !== '' ? why : fallback
}

/// One finished task's counters. `skipped` covers selection entries that were
/// refused before a transfer started (unsafe names, files that vanished).
export interface TaskSummary {
  done: number
  failed: number
  cancelled: number
  skipped: number
  total: number
}

export function summarizeTask(
  children: ProgressChild[],
  skipped = 0,
): TaskSummary {
  let done = 0
  let failed = 0
  let cancelled = 0
  for (const child of children) {
    if (child.status === 'done') done += 1
    else if (child.status === 'error') failed += 1
    else if (child.status === 'cancelled') cancelled += 1
  }
  return {
    done,
    failed,
    cancelled,
    skipped,
    total: children.length + skipped,
  }
}

/// Maps an absolute remote path (Windows or POSIX) to the slash-separated
/// path below `base`. Returns null when `path` is not inside `base`, and `''`
/// for `base` itself, so callers can build a local tree without ever joining
/// an absolute path or a `..`.
export function relativeUnder(base: string, path: string): string | null {
  const clean = (value: string) => value.replace(/\\/g, '/').replace(/\/+$/, '')
  const root = clean(base)
  const full = clean(path)
  if (root === '') return full
  const caseInsensitive = /^[A-Za-z]:/.test(root) || root.startsWith('//')
  const left = caseInsensitive ? root.toLowerCase() : root
  const right = caseInsensitive ? full.toLowerCase() : full
  if (right === left) return ''
  if (!right.startsWith(left + '/')) return null
  return full.slice(root.length + 1)
}

export type DownloadMode = 'directory' | 'files-only'

export interface DirectoryScope {
  isSecureContext?: boolean
  showSaveFilePicker?: unknown
  showDirectoryPicker?: unknown
}

/// Preserving a remote folder tree needs a writable directory handle, which
/// only the File System Access API offers -- and only on a secure context.
/// Everything else degrades to one Save button per file, structure dropped.
export function downloadModeFor(scope: DirectoryScope): DownloadMode {
  return scope.isSecureContext === true &&
    typeof scope.showSaveFilePicker === 'function' &&
    typeof scope.showDirectoryPicker === 'function'
    ? 'directory'
    : 'files-only'
}

/// Offer tokens the file panel puts on the wire. The host echoes them on
/// `accept`/`reject` so a late or foreign reply cannot complete another
/// upload. Keeping them in one namespace lets the shared file channel tell
/// our own stale replies apart from a chat/clipboard upload's token.
export function fileUploadRequestToken(seq: number): string {
  return `u${seq}`
}

export function isFileUploadRequestToken(
  token: string | null | undefined,
): boolean {
  return typeof token === 'string' && /^u\d+$/.test(token)
}

/// Tokens owned by another flow on the shared file channel. Their replies
/// must never be cancelled or consumed by the file panel.
export function isForeignUploadRequestToken(
  token: string | null | undefined,
): boolean {
  return typeof token === 'string' && /^(chat|clipboard)-/.test(token)
}

/// One offer the file panel put on the wire. Hosts that echo the request token
/// match by token; old hosts (for example 0.12.402) answer offers strictly in
/// order without echoing it, so the oldest unanswered entry is the owner.
export interface UploadOfferAttempt {
  token: string
  abandoned: boolean
  /// Welcomed-session epoch this offer was sent on, when the connection
  /// exposes one. The host restarts its upload-id counter on every new
  /// session and never answers offers from the previous socket, so an entry
  /// left over from an older epoch can never own a reply on the new one.
  epoch?: number
  /// Wall-clock time the offer went on the wire. Used to retire an abandoned
  /// entry after its reply window expired: a host that never answered it
  /// cannot still keep it in its FIFO order, and leaving the entry in the
  /// ledger would make every later untagged reply look stale.
  sentAt?: number
}

/// Drop abandoned attempts whose reply window already expired. Old hosts
/// answer offers in order, so an abandoned entry normally stays in the ledger
/// until its late reply arrives and can be consumed. If the host never
/// received that offer (for example a frame lost on a live session, or an
/// offer the user cancelled before the host processed it), the entry would
/// otherwise poison the FIFO ledger forever: the next untagged `accept` pops
/// it, cancels the freshly accepted upload slot, and every later upload times
/// out. Retiring only abandoned entries past `maxAgeMs` keeps recent
/// cancelled offers in order while letting a wedged session recover. Entries
/// without `sentAt` (test doubles or legacy entries) are left alone.
export function pruneStaleUploadOffers(
  offers: UploadOfferAttempt[],
  now: number,
  maxAgeMs: number,
): void {
  if (!Number.isFinite(now) || !Number.isFinite(maxAgeMs) || maxAgeMs < 0) {
    return
  }
  for (let index = offers.length - 1; index >= 0; index -= 1) {
    const attempt = offers[index]!
    if (!attempt.abandoned || attempt.sentAt === undefined) continue
    if (now - attempt.sentAt >= maxAgeMs) offers.splice(index, 1)
  }
}

export type UploadOfferReplyClaim = 'active' | 'stale' | 'none'

/// Untagged hosts answer offers strictly in FIFO order, but a client that
/// retries an offer after a stale reply removes the superseded attempt from
/// the panel ledger. If that superseded offer had already reached the host,
/// its delayed `accept` arrives later with no ledger entry to claim it. It
/// must still be cancelled (by id), or the host keeps one of its eight upload
/// slots and a `.part` file until idle reclaim; a few such leaks make every
/// later upload fail with "too many active uploads".
export interface SupersededUntaggedOffers {
  pending: number
  expiresAt: number
}

export function noteSupersededUntaggedOffer(
  state: SupersededUntaggedOffers,
  now: number,
  ttlMs: number,
): void {
  if (!Number.isFinite(now) || !Number.isFinite(ttlMs) || ttlMs <= 0) return
  if (now > state.expiresAt) state.pending = 0
  state.pending += 1
  state.expiresAt = now + ttlMs
}

/// True when an untagged `accept` with no ledger entry should be cancelled as
/// the late answer to a superseded attempt. The window is bounded so a stray
/// accept from another flow is never cancelled forever.
export function consumeSupersededUntaggedOffer(
  state: SupersededUntaggedOffers,
  now: number,
): boolean {
  if (state.pending <= 0) return false
  if (now > state.expiresAt) {
    state.pending = 0
    state.expiresAt = 0
    return false
  }
  state.pending -= 1
  if (state.pending === 0) state.expiresAt = 0
  return true
}

/// Drop offer attempts sent on an earlier session. Must run before sending a
/// new offer (and before matching an untagged reply): old hosts answer offers
/// strictly in FIFO order, so a leftover abandoned entry would otherwise be
/// popped by the new session's untagged `accept`, cancelling the current
/// upload's host slot and making every later upload time out.
export function pruneUploadOffersForEpoch(
  offers: UploadOfferAttempt[],
  epoch: number | null | undefined,
): void {
  if (epoch === null || epoch === undefined) return
  for (let index = offers.length - 1; index >= 0; index -= 1) {
    const attemptEpoch = offers[index]!.epoch
    if (attemptEpoch !== undefined && attemptEpoch !== epoch) {
      offers.splice(index, 1)
    }
  }
}

/// Consume a reply that can only belong to an abandoned attempt. Old hosts
/// answer offers in order, so a late `reject`/`error`/`forbidden_path` or an
/// untagged `accept` that arrives while no offer wait is active still owns the
/// oldest ledger entry. Dropping that entry matters: otherwise the next
/// upload pops the stale attempt instead of its own reply and cancels the
/// wrong host slot, making every later upload time out.
export function consumeStaleUploadOfferReply(
  offers: UploadOfferAttempt[],
  request: string | null | undefined,
): void {
  const token = uploadReplyRequestToken(request)
  if (token !== '') {
    if (!isFileUploadRequestToken(token)) return
    const index = offers.findIndex((item) => item.token === token)
    if (index >= 0) offers.splice(index, 1)
    return
  }
  if (offers[0]?.abandoned) offers.shift()
}

/// Claim the outstanding offer an `accept`/`reject`/`error` answer belongs to.
/// Returning `stale` means the reply belonged to an abandoned attempt (already
/// popped); the current waiter keeps waiting for its own reply instead of
/// re-offering, which would race a slow host into duplicate offers and burn
/// the retry budget. Returning `none` means the reply is foreign or does not
/// match this wait.
export function claimUploadOfferReply(
  offers: UploadOfferAttempt[],
  waiter: { kind?: string; request?: string } | null | undefined,
  request: string | null | undefined,
): UploadOfferReplyClaim {
  if (waiter?.kind !== 'offer') {
    consumeStaleUploadOfferReply(offers, request)
    return 'none'
  }
  const token = uploadReplyRequestToken(request)
  if (token !== '') {
    if (waiter.request !== undefined && waiter.request !== token) {
      consumeStaleUploadOfferReply(offers, token)
      return 'none'
    }
    const index = offers.findIndex((item) => item.token === token)
    if (index >= 0) offers.splice(index, 1)
    return 'active'
  }
  const oldest = offers[0]
  if (!oldest) {
    // Every offer this panel sends is in the ledger before it goes on the
    // wire. With no outstanding entry an untagged reply cannot be proven to
    // belong to this wait (it may be a stray reply from another flow sharing
    // the file channel), so keep waiting instead of failing or completing the
    // current attempt by accident.
    return 'none'
  }
  offers.shift()
  if (oldest.abandoned) return 'stale'
  if (waiter.request !== undefined && oldest.token !== waiter.request) {
    return 'stale'
  }
  return 'active'
}

/// Budget for one upload's attempt loop. A genuine reconnect or timeout
/// counts against `uploadAttemptLimit`. An old host's untagged FIFO reply that
/// matched an abandoned offer causes a bookkeeping re-offer; several cancelled
/// offers left in the ledger must not exhaust the ordinary retry budget
/// before the current file gets its own accept, so those retries use their own
/// (still bounded) budget.
export const uploadAttemptLimit = 5
export const uploadStaleRetryLimit = 256
export function uploadRetryLimitReached(
  attempts: number,
  staleRetries = 0,
): boolean {
  return attempts > uploadAttemptLimit || staleRetries > uploadStaleRetryLimit
}

/// Identity of one resumable upload. The host keeps a `.part` keyed by the
/// same logical file: destination folder plus the relative path and size. The
/// host address is included so two different hosts never share an offset.
export function uploadResumeKey(
  host: string,
  destination: string,
  path: string,
  size: number,
): string {
  return [
    'molink.upload.v1',
    encodeURIComponent(host),
    encodeURIComponent(destination),
    encodeURIComponent(path),
    String(size),
  ].join('|')
}

function clampUploadOffset(offset: number, size: number): number {
  if (!Number.isSafeInteger(offset) || offset < 0) return 0
  return offset > size ? size : offset
}

/// Remembers the host-confirmed prefix of an interrupted upload. Zero (or a
/// complete file) clears the entry: there is nothing left to resume then.
export function saveUploadOffset(
  store: OffsetStore,
  key: string,
  offset: number,
  size: number,
): void {
  const value = clampUploadOffset(offset, size)
  try {
    if (value <= 0 || value >= size) {
      store.removeItem(key)
      return
    }
    store.setItem(key, String(value))
  } catch {
    // Storage can be disabled; a manual retry still resumes from what the
    // host reports in its `accept` answer.
  }
}

export function loadUploadOffset(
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
  // A complete offset leaves nothing to resume: start a fresh upload instead
  // of offering the host the whole file size as a prefix hint.
  if (!Number.isSafeInteger(value) || value <= 0 || value >= size) return 0
  return value
}

export function clearUploadOffset(store: OffsetStore, key: string): void {
  try {
    store.removeItem(key)
  } catch {
    // Nothing to clean up when storage is unavailable.
  }
}

/// Parses `webkitRelativePath` / dropped paths into a flat local source.
/// The first path segment of every entry is the picked folder's name, so the
/// tree root is that name rather than an invisible `''`.
export function sourceFromInputFiles(
  files: Array<{ file: File; path?: string; size?: number }>,
  fallbackRoot = '',
): {
  rootName: string
  files: Array<{ file: File; path: string; size: number }>
  dirs: string[]
} {
  const entries = files
    .map((item) => ({
      file: item.file,
      path: normalizeRelativePath(item.path ?? item.file.name),
      size: item.size ?? item.file.size,
    }))
    .filter((item) => item.path !== '')
  const first = entries[0]?.path ?? ''
  const rootName = first.includes('/')
    ? first.slice(0, first.indexOf('/'))
    : fallbackRoot
  const dirs = new Set<string>()
  if (rootName !== '') dirs.add(rootName)
  for (const entry of entries) {
    const parts = entry.path.split('/')
    for (let index = 1; index < parts.length; index += 1) {
      dirs.add(parts.slice(0, index).join('/'))
    }
  }
  return { rootName, files: entries, dirs: [...dirs].filter(Boolean) }
}
