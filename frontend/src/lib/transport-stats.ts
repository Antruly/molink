/// The `transport` block a `/api/stats` session row carries: which carrier
/// moves that viewer's control and file bytes, and why it is not QUIC. It is
/// the same answer the host prints as `session transport=...` when the viewer
/// connects, read from the row so the panel can name the carrier without
/// opening the console.
export interface HostSessionTransport {
  label?: string
  protocol?: string
  path?: string
  carrier?: string
  reason?: string
}

export interface SessionTransportBadge {
  /// Short label the log also uses: "quic", "ws", "quic-relay", ...
  label: string
  /// True when control/file bytes really travel on QUIC.
  quic: boolean
  /// Why QUIC was not used, or empty on a QUIC carrier.
  reason: string
  /// "direct", "relay" or the P2P path name; empty when unknown.
  path: string
}

function text(value: unknown): string {
  return typeof value === 'string' ? value.trim() : ''
}

/// What the session row's transport badge should show. Null when the core
/// does not report the block (an older core), so the row stays as it was
/// instead of printing an empty carrier. A fallback always carries a reason
/// from the host; if one is missing the badge still names the label.
export function sessionTransport(
  transport: HostSessionTransport | null | undefined,
): SessionTransportBadge | null {
  if (!transport) return null
  const label = text(transport.label) || text(transport.protocol)
  if (label === '') return null
  const carrier = text(transport.carrier)
  const reason = text(transport.reason)
  // A QUIC carrier never has a fallback reason; a fallback without the field
  // (an old or hand-built payload) is still not QUIC.
  const quic = carrier === 'quic'
  return {
    label,
    quic,
    reason: quic ? '' : reason,
    path: text(transport.path),
  }
}
