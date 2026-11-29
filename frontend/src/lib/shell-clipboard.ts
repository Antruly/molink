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
