/// Reconnect pacing after the socket drops. A dropped socket is not the same
/// as a refused connect: the host may be restarting, the Wi-Fi may be roaming
/// or a NAT mapping may be rebuilding, and any of those can take a few
/// seconds. Three attempts inside two seconds then a one-minute wait turns a
/// short outage into an ended session -- a file download that was half done
/// never gets the chance to resume.
///
/// The ladder covers the first ~28 seconds, which also fits inside the file
/// panel's 30-second stall re-arm: a transfer waiting for the link comes back
/// from the same offset instead of failing.
export const kRetryLadderMs = [0, 1000, 2000, 5000, 8000, 12000] as const

/// The gap before the next fast attempt, or null when the ladder is spent and
/// the caller should show the disconnected state and drop to the slow loop.
export function retryDelayMs(attempt: number): number | null {
  if (!Number.isInteger(attempt) || attempt < 0) return null
  return kRetryLadderMs[attempt] ?? null
}
