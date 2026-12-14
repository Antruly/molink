/// One `clipboard` action=applied receipt, as the host sends it to a viewer
/// that declared `capabilities.clipboard.ack` (docs/protocol.md §4.5).
///
/// The receipt describes the copy that just happened, not a running total: the
/// byte counts are what landed on the host clipboard this time, and
/// `htmlDropped` names the cap that cost the formatting when the text arrived
/// alone.
export interface ClipboardReceipt {
  textBytes: number
  htmlBytes: number
  /// `too_large` / `no_rich_text`, or '' when the fragment landed.
  htmlDropped: string
}

/// Reads a receipt out of a decoded control message, tolerating a host that
/// omits fields or sends a JSON string where a count belongs: a malformed
/// receipt must not turn into a negative byte count or a bogus drop reason.
export function clipboardReceiptOf(message: {
  text_bytes?: unknown
  html_bytes?: unknown
  html_dropped?: unknown
}): ClipboardReceipt {
  const count = (value: unknown): number =>
    typeof value === 'number' && Number.isFinite(value) && value > 0
      ? Math.floor(value)
      : 0
  return {
    textBytes: count(message.text_bytes),
    htmlBytes: count(message.html_bytes),
    htmlDropped:
      typeof message.html_dropped === 'string' ? message.html_dropped : '',
  }
}

/// The toast key a receipt deserves, or '' for none.
///
/// A copy that landed whole needs no notice — it would fire on every Ctrl+C —
/// but a fragment the host had to drop is exactly what makes a paste look
/// broken, and it is not visible anywhere else in the session UI.
export function clipboardReceiptNotice(receipt: ClipboardReceipt): string {
  if (receipt.htmlDropped === 'too_large') return 'clipboardHtmlTooLarge'
  if (receipt.htmlDropped === 'no_rich_text') return 'clipboardHtmlNoRichText'
  return ''
}
