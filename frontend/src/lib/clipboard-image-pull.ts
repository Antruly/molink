/// Bringing a host clipboard image into *this viewer's* clipboard when there
/// is no local core behind the page.
///
/// A browser that opened `http://192.168.2.20:28418` has no staging APIs of
/// its own: `/api/clipboard-stage` and `/api/clipboard-image-apply` reach the
/// *host*, so the shared download path (stage there, apply there) would write
/// the host clipboard instead of the user's. The image therefore stays in
/// memory and goes straight into the browser clipboard with
/// `navigator.clipboard.write` (`writeLocalClipboardImage`), which is what the
/// text path already does.
///
/// Everything in the module is pure so the decisions can be unit tested
/// without a browser: which mechanism the page has, how a refused write is
/// named, and whether the ranges of one pull form a complete PNG.

/// Which mechanism this page can use for an image write.
export type ImageWriteSupport =
  /// `navigator.clipboard.write` + `ClipboardItem` in a secure context.
  | 'ok'
  /// `http://<lan-ip>` is not a secure context, so `navigator.clipboard` is
  /// undefined: nothing can be written from this page.
  | 'insecure'
  /// Secure context, but no image-capable clipboard API (Firefox without
  /// `ClipboardItem`, an old WebView, the Android bridge with its text slot).
  | 'unsupported'

export interface ImageWriteEnv {
  secureContext: boolean
  clipboardItem: boolean
  write: boolean
}

export function imageWriteSupport(env: ImageWriteEnv): ImageWriteSupport {
  if (!env.secureContext) return 'insecure'
  if (!env.clipboardItem || !env.write) return 'unsupported'
  return 'ok'
}

/// The failure code for a write that was attempted and refused. A permission
/// or focus refusal is worth naming (`not focused` is what a background tab
/// hits); everything else is a plain transfer failure so the banner keeps its
/// usual wording.
export function imageWriteFailure(error: unknown): string {
  const name =
    typeof error === 'object' && error !== null &&
    typeof (error as { name?: unknown }).name === 'string'
      ? (error as { name: string }).name
      : ''
  if (name === 'NotAllowedError' || name === 'SecurityError') {
    return 'remote_clipboard_browser_denied'
  }
  // Thrown by writeLocalClipboardImage before touching the clipboard.
  if (error instanceof Error) {
    if (error.message === 'remote_clipboard_browser_insecure') return error.message
    if (error.message === 'remote_clipboard_browser_unsupported') return error.message
  }
  return 'remote_clipboard_failed'
}

/// One PNG assembled from `clipboard-pull` ranges (0x18 packets).
///
/// The ranges arrive in order with explicit offsets. Anything that does not
/// continue the stream at exactly `received` bytes -- a repeat, a gap, or a
/// range that would run past the announced size -- fails the pull instead of
/// producing a corrupt PNG that the browser would accept and paste as a broken
/// image. `take()` refuses a short stream for the same reason.
export class ImagePullBuffer {
  private readonly parts: Uint8Array[] = []
  private readonly expected: number
  private received = 0

  constructor(expected: number) {
    this.expected = expected
  }

  get bytes(): number {
    return this.received
  }

  get complete(): boolean {
    return this.expected > 0 && this.received === this.expected
  }

  /// Appends one range. Returns false when it does not continue the stream.
  append(offset: number, chunk: Uint8Array): boolean {
    if (offset !== this.received) return false
    if (this.received + chunk.byteLength > this.expected) return false
    // The socket may reuse its buffer for the next frame.
    this.parts.push(new Uint8Array(chunk))
    this.received += chunk.byteLength
    return true
  }

  /// The finished PNG, or null while bytes are still missing.
  take(): Uint8Array | null {
    if (!this.complete) return null
    const out = new Uint8Array(this.expected)
    let at = 0
    for (const part of this.parts) {
      out.set(part, at)
      at += part.byteLength
    }
    return out
  }
}

/// A PNG starts with the 8-byte signature. The pull is byte-exact, so this is
/// only a guard against a host that announced an image but served something
/// else (a leftover file range, a truncated upload).
export function looksLikePng(bytes: Uint8Array): boolean {
  if (bytes.byteLength < 8) return false
  const signature = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]
  for (let i = 0; i < signature.length; i += 1) {
    if (bytes[i] !== signature[i]) return false
  }
  return true
}
