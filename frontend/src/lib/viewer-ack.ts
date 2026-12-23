/// The frame-acknowledgement window `/api/stats.sessions[].viewer` reports:
/// pictures the host put on the wire that the viewer has not confirmed
/// painted (`inflight_frames`) and the number it may hold unpainted
/// (`ack_window`), derived from the viewer's own paint cadence. Kept out of
/// the components so both cards and the page probe share one reading.
export interface ViewerAckSample {
  /// True only when this viewer advertises `frame_ack` and the host narrowed
  /// its send window for it. Absent on older cores.
  frame_ack?: boolean
  /// Pictures sent and not yet acknowledged as painted.
  inflight_frames?: number
  /// How many pictures this viewer may hold unpainted at once.
  ack_window?: number
  /// Milliseconds between the viewer's last acknowledgements, averaged by
  /// the host. 0 until two acks have arrived.
  ack_interval_ms?: number
}

export interface ViewerAckView {
  inflight: number
  window: number
  /// True when the unpainted count reached the window, the point where the
  /// host holds the next picture back.
  held: boolean
}

/// The session line's unpainted-frames reading, or null when there is nothing
/// to print: a viewer that does not acknowledge frames (legacy viewer or
/// older core), the first ack before a window exists, or a viewer that has
/// painted everything sent so far.
export function viewerAckView(
  viewer: ViewerAckSample | null | undefined,
): ViewerAckView | null {
  if (!viewer || viewer.frame_ack !== true) return null
  const inflight = viewer.inflight_frames
  const window = viewer.ack_window
  if (
    typeof inflight !== 'number' ||
    !Number.isFinite(inflight) ||
    inflight <= 0
  ) {
    return null
  }
  if (typeof window !== 'number' || !Number.isFinite(window) || window < 1) {
    return null
  }
  return { inflight, window, held: inflight >= window }
}
