/// The host's own verdict about its capture loop: the five names
/// `capture_liveness_name()` prints in the core (`live` / `idle` / `paused` /
/// `stalled` / `unknown`). A host older than 0.12.325 sends none of it.
export type HostCaptureState = 'live' | 'idle' | 'paused' | 'stalled' | 'unknown'

/// The one verdict a viewer has to act on. `stalled` means the host is
/// expected to sample — someone is watching — but its screen reads stopped, so
/// the picture will never change again; the pane can say so instead of looking
/// like a frozen desktop.
///
/// The other names are not faults: `idle` is a still desktop that is still
/// being read, `paused` is the capture thread asleep because nobody watches
/// (impossible while this viewer is attached), `live` is normal, `unknown` is
/// startup, and a missing value is an older host that cannot answer.
export function hostCaptureStalled(state: string | null | undefined): boolean {
  return state === 'stalled'
}
