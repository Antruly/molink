/// Rules for re-requesting a download whose session went away.
///
/// A reconnect gives the page a fresh socket, and the host hands the same file
/// out under a new transfer id. Between those two events the page must be able
/// to say three different things -- "wait for the session", "the host already
/// answered", "ask again" -- and getting it wrong is invisible: the bytes just
/// stop arriving until the stall timer ends the transfer. Keeping the rule in
/// one testable function is what lets the retry be exercised without a browser.

/// How long the page waits before asking a second time. The host answers a
/// healthy request in milliseconds; this is only the gap that keeps a lost
/// request from spending the whole stall window on one attempt.
export const kResumeRetryMs = 2000

/// Upper bound on re-requests for one dropped link. Each one is a full
/// `file.request`; the host keeps the transfer until the session ends, so a
/// handful is enough to cover a lost frame and still leaves the stall timer as
/// the final authority.
export const kResumeMaxAttempts = 6

export interface ResumeJob {
  /// Host transfer id. 0 means no live transfer: the reconnect path resets it
  /// when it notices the link dropped, and `sending` fills it again.
  id: number
  /// Bytes the viewer already holds.
  received: number
  finishing: boolean
  cancelled: boolean
  /// Re-requests already sent since the link dropped.
  resumeAttempts: number
  /// When the last re-request went out (ms since epoch); 0 before the first.
  requestedAt: number
}

export type ResumeDecision =
  /// The job is over; nothing to do.
  | 'settled'
  /// No authenticated session yet, or the retry gap has not elapsed.
  | 'wait'
  /// The host answered the request; the chunk stream owns the transfer again.
  | 'accepted'
  /// The request was never answered and the attempts are spent.
  | 'give-up'
  /// Send `file.request` again for the same path.
  | 'send'

export function reissueDecision(
  job: ResumeJob,
  sessionLive: boolean,
  now: number,
  retryMs: number = kResumeRetryMs,
): ResumeDecision {
  if (job.finishing || job.cancelled) return 'settled'
  // A request sent before the host welcomed the session is refused and the
  // socket is closed with 1008, which the page treats as final. Wait for the
  // authenticated state instead of racing the handshake.
  if (!sessionLive) return 'wait'
  if (job.id !== 0) return 'accepted'
  if (job.resumeAttempts >= kResumeMaxAttempts) return 'give-up'
  if (job.requestedAt !== 0 && now - job.requestedAt < retryMs) return 'wait'
  return 'send'
}
