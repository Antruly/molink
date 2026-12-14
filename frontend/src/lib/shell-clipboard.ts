/// Local-clipboard access for a page hosted by the Android shell.
///
/// `http://<host>:28418` is not a secure context, so `navigator.clipboard` is
/// usually undefined inside the WebView. The shell exposes
/// `window.MolinkClipboard` instead (Kotlin `MolinkClipboard`), whose methods
/// return a JSON envelope. Android 10+ only lets the focused app read the
/// clipboard, so a read can legitimately come back empty or with
/// `error: "background"`; callers show the "copy once first" hint rather than
/// sending an empty paste to the host.
///
/// Everything here falls back to `navigator.clipboard` when the bridge is
/// absent, so the desktop page behaves exactly as before.

export const CLIPBOARD_ERROR_UNTRUSTED = 'untrusted'
export const CLIPBOARD_ERROR_BACKGROUND = 'background'
export const CLIPBOARD_ERROR_UNAVAILABLE = 'unavailable'

export interface MolinkClipboardBridge {
  /** Returns `{"ok":true,"text":"…"}` or `{"ok":false,"error":"…"}`. */
  getText(): string
  /** Returns `{"ok":true}` or `{"ok":false,"error":"…"}`. */
  setText(text: string): string
}

export interface ClipboardResponse {
  ok: boolean
  text: string
  error: string | null
}

/// Tolerant parse of the native envelope. Anything unexpected is a failure,
/// never an exception and never a silent empty success.
export function parseClipboardResponse(raw: unknown): ClipboardResponse {
  if (typeof raw !== 'string' || raw.trim() === '') {
    return { ok: false, text: '', error: 'malformed' }
  }
  let value: unknown
  try {
    value = JSON.parse(raw)
  } catch {
    return { ok: false, text: '', error: 'malformed' }
  }
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    return { ok: false, text: '', error: 'malformed' }
  }
  const record = value as Record<string, unknown>
  if (record.ok !== true) {
    const error =
      typeof record.error === 'string' && record.error !== ''
        ? record.error
        : 'unknown'
    return { ok: false, text: '', error }
  }
  return {
    ok: true,
    text: typeof record.text === 'string' ? record.text : '',
    error: null,
  }
}

/// The Android shell's bridge, or null in a plain browser / desktop shell.
export function nativeClipboardBridge(): MolinkClipboardBridge | null {
  if (typeof window === 'undefined') return null
  const candidate = (
    window as unknown as { MolinkClipboard?: Partial<MolinkClipboardBridge> }
  ).MolinkClipboard
  if (
    candidate === undefined ||
    typeof candidate.getText !== 'function' ||
    typeof candidate.setText !== 'function'
  ) {
    return null
  }
  return candidate as MolinkClipboardBridge
}

export function localClipboardReadable(): boolean {
  if (nativeClipboardBridge() !== null) return true
  return (
    typeof navigator !== 'undefined' &&
    typeof navigator.clipboard?.readText === 'function'
  )
}

export function localClipboardWritable(): boolean {
  if (nativeClipboardBridge() !== null) return true
  return (
    typeof navigator !== 'undefined' &&
    typeof navigator.clipboard?.writeText === 'function'
  )
}

/// True when this page can put an image on its own clipboard.
///
/// The Android bridge has a single text slot, and a page served over plain
/// `http://<lan-ip>` is not a secure context, so both answer false: there the
/// host's image keeps the old behaviour (nothing lands locally) instead of a
/// toast on every copy.
export function imageClipboardWritable(): boolean {
  if (typeof window !== 'undefined' && nativeClipboardBridge() !== null) {
    return false
  }
  // A page served over plain http from a LAN address is not a secure context:
  // `navigator.clipboard` is undefined there, so there is nothing to enable.
  if (typeof window !== 'undefined' && window.isSecureContext !== true) {
    return false
  }
  if (typeof navigator === 'undefined') return false
  return (
    typeof navigator.clipboard?.write === 'function' &&
    typeof ClipboardItem === 'function'
  )
}

/// Puts a PNG on this machine's clipboard together with the text the host
/// copied beside it. Throws `remote_clipboard_browser_*` codes instead of
/// returning false so the caller can name an insecure context or a missing
/// API apart from a browser that refused the write.
export async function writeLocalClipboardImage(
  png: Uint8Array,
  text: string,
): Promise<void> {
  if (typeof window !== 'undefined' && nativeClipboardBridge() !== null) {
    throw new Error('remote_clipboard_browser_unsupported')
  }
  if (typeof window !== 'undefined' && window.isSecureContext !== true) {
    throw new Error('remote_clipboard_browser_insecure')
  }
  if (!imageClipboardWritable()) {
    throw new Error('remote_clipboard_browser_unsupported')
  }
  const flavours: Record<string, Blob> = {
    // A fresh copy: the caller's view may sit in a larger buffer whose type
    // TS cannot narrow to `ArrayBuffer`.
    'image/png': new Blob([new Uint8Array(png)], { type: 'image/png' }),
  }
  if (text !== '') {
    // Both flavours in one item: a paste into a text target still finds the
    // text that was copied with the image.
    flavours['text/plain'] = new Blob([text], { type: 'text/plain' })
  }
  await navigator.clipboard.write([new ClipboardItem(flavours)])
}

/// True when this page can publish two clipboard flavours at once.
///
/// `navigator.clipboard.write` + `ClipboardItem` is what a browser uses to put
/// `text/html` and `text/plain` on the same clipboard entry. The Android shell
/// bridge has a single text slot, so it never qualifies and the caller keeps
/// the plain-text path.
export function richClipboardWritable(): boolean {
  if (typeof window !== 'undefined' && nativeClipboardBridge() !== null) {
    return false
  }
  return (
    typeof navigator !== 'undefined' &&
    typeof navigator.clipboard?.write === 'function' &&
    typeof ClipboardItem === 'function'
  )
}

/// True when this page can read a clipboard entry with all of its flavours
/// (`navigator.clipboard.read()`), which is what carries `text/html` out of a
/// local copy. Distinct from [richClipboardWritable]: a browser can write
/// `ClipboardItem`s yet refuse to read them back.
export function richClipboardReadable(): boolean {
  if (typeof window !== 'undefined' && nativeClipboardBridge() !== null) {
    return false
  }
  return (
    typeof navigator !== 'undefined' &&
    typeof navigator.clipboard?.read === 'function' &&
    typeof ClipboardItem === 'function'
  )
}

/// The local clipboard as it should travel: the text plus the `text/html`
/// fragment that belongs to the same entry.
export interface LocalClipboardRead {
  text: string
  html: string
}

/// The host caps `html` at 512 KiB, counted in UTF-8 bytes, and never stores a
/// fragment without the text it describes (echo suppression is keyed on the
/// text). The page therefore has to answer the same questions before sending:
/// no text means no fragment, an empty fragment is a plain copy, and an
/// oversize fragment is dropped while the text still travels.
export const MAX_LOCAL_HTML_BYTES = 512 * 1024

export function pickClipboardHtml(text: string, html: unknown): string {
  if (text === '' || typeof html !== 'string' || html === '') return ''
  if (new TextEncoder().encode(html).length > MAX_LOCAL_HTML_BYTES) return ''
  return html
}

/// Reads the phone's clipboard. Rejects (with the native error code in the
/// message) instead of resolving to "" on a background read; an empty string
/// from a successful read means the clipboard really is empty.
export async function readLocalClipboardText(): Promise<string> {
  const bridge = nativeClipboardBridge()
  if (bridge !== null) {
    const result = parseClipboardResponse(bridge.getText())
    if (!result.ok) throw new Error(result.error ?? CLIPBOARD_ERROR_UNAVAILABLE)
    return result.text
  }
  if (!localClipboardReadable()) throw new Error(CLIPBOARD_ERROR_UNAVAILABLE)
  return navigator.clipboard.readText()
}

/// One read of the local clipboard with its formatting.
///
/// `navigator.clipboard.read()` is the only way to see `text/html`, but it is
/// also the call a browser gates on the `clipboard-read` permission and, in
/// Chrome, on a user gesture. The automatic one-second poll must never turn
/// into a permission prompt every second, so it only uses the rich read once
/// the permission query already says `granted`. `gesture` is the explicit
/// "send clipboard to remote" click: there a prompt is expected and allowed,
/// so the rich read is attempted directly.
///
/// Every failure degrades to [readLocalClipboardText]: the paste still works,
/// it just loses the formatting. An empty `text` with a non-empty `html` is
/// reported as no text, matching what the host accepts.
export async function readLocalClipboardRichText(
  options: { gesture?: boolean } = {},
): Promise<LocalClipboardRead> {
  if (nativeClipboardBridge() !== null || !richClipboardReadable()) {
    return { text: await readLocalClipboardText(), html: '' }
  }
  const attempt = options.gesture === true || (await richReadGranted())
  if (attempt) {
    try {
      const items = await navigator.clipboard.read()
      for (const item of items) {
        const read = await itemFlavours(item)
        if (read.text !== '' || read.html !== '') {
          return { text: read.text, html: pickClipboardHtml(read.text, read.html) }
        }
      }
      return { text: '', html: '' }
    } catch {
      // Denied, unfocused, or a browser that only pretends to implement it.
      // The plain read below still yields the text.
    }
  }
  return { text: await readLocalClipboardText(), html: '' }
}

/// Both flavours of one clipboard item, read independently: a copy can publish
/// `text/html` without `text/plain` (some editors do), and the text is then
/// empty rather than invented.
async function itemFlavours(item: ClipboardItem): Promise<LocalClipboardRead> {
  let text = ''
  let html = ''
  if (item.types.includes('text/plain')) {
    text = await (await item.getType('text/plain')).text()
  }
  if (item.types.includes('text/html')) {
    html = await (await item.getType('text/html')).text()
  }
  return { text, html }
}

/// Whether the page already holds the `clipboard-read` permission. `unknown`
/// (query unsupported, or the browser answers `prompt`) is treated as "do not
/// ask": the automatic poll stays on plain text until a user gesture grants it.
async function richReadGranted(): Promise<boolean> {
  if (!richClipboardReadable()) return false
  const permissions = (
    navigator as unknown as {
      permissions?: {
        query?: (descriptor: { name: string }) => Promise<{ state: string }>
      }
    }
  ).permissions
  if (typeof permissions?.query !== 'function') return false
  try {
    const status = await permissions.query({ name: 'clipboard-read' })
    return status.state === 'granted'
  } catch {
    return false
  }
}

/// Writes the phone's clipboard. Returns false when no mechanism exists or
/// the native write refused; never throws.
export async function writeLocalClipboardText(text: string): Promise<boolean> {
  const bridge = nativeClipboardBridge()
  if (bridge !== null) {
    return parseClipboardResponse(bridge.setText(text)).ok
  }
  if (!localClipboardWritable()) return false
  try {
    await navigator.clipboard.writeText(text)
    return true
  } catch {
    return false
  }
}

/// Writes text plus its `text/html` flavour into this machine's clipboard.
///
/// The host sends a fragment when the copied value was formatted (a browser
/// selection, a word processor paragraph). Both flavours go into one
/// `ClipboardItem`, so a rich editor pastes the formatting while a plain
/// editor still finds `text/plain`. Everything that cannot publish html --
/// the Android bridge, a browser without `ClipboardItem`, an html write that
/// the browser refuses (malformed fragment, no focus) -- degrades to the plain
/// text write; the paste still works, it just loses the formatting.
export async function writeLocalClipboardRichText(
  text: string,
  html: string,
): Promise<boolean> {
  if (html === '' || !richClipboardWritable()) {
    return writeLocalClipboardText(text)
  }
  try {
    await navigator.clipboard.write([
      new ClipboardItem({
        'text/html': new Blob([html], { type: 'text/html' }),
        'text/plain': new Blob([text], { type: 'text/plain' }),
      }),
    ])
    return true
  } catch {
    return writeLocalClipboardText(text)
  }
}
