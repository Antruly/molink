// Close-code contract between host and viewer.
//
// The host closes the session with a numeric code; the text is for humans and
// may be reworded or localized. Branching on the text is what broke the relay
// fallback once already: an ICE path failure used to arrive as `going_away`
// with the English reason "ICE path failed", and this page compared the exact
// string. Now `ice_failed` is an application-private WebSocket code
// (4000-4999), so the number alone identifies the condition.

/// The host gave up on the ICE path; the same session is still reachable
/// through the fixed relay.
export const ICE_FAILED_CLOSE_CODE = 4001

/// The reason text the host still sends next to `ICE_FAILED_CLOSE_CODE` for
/// viewers that only had the string to go on.
export const ICE_FAILED_REASON = 'ICE path failed'

/// True when a close means "P2P is gone, reconnect through the relay".
///
/// The code wins; the text is only a fallback for hosts that predate the
/// number, and it is matched case-insensitively after trimming so a stray
/// space cannot silently disable the fallback again.
export function isIcePathFailure(code: number, reason: string): boolean {
  if (code === ICE_FAILED_CLOSE_CODE) return true
  return reason.trim().toLowerCase() === ICE_FAILED_REASON.toLowerCase()
}
