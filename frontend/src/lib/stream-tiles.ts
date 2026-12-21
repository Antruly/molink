/**
 * When a tile picture must not replace a stream picture.
 *
 * The host can hand the picture back to tiles at any moment: a capture-source
 * swap (lock screen, UAC, monitor change) restarts the encoder and it streams
 * tiles until the new stream is warm. Painting those made the picture flash to
 * tiles and stutter for several seconds, so a partial tile frame is ignored
 * while a stream picture is still fresh, and the last stream picture stays.
 *
 * The one thing this must never do is hold the picture of a page that has
 * never painted a stream frame at all: a session that starts on tiles (no
 * stream encoder on the host, or a viewer that only declared tiles) would drop
 * every delta for the whole window and show nothing but the periodic
 * keyframes. `kNeverPainted` is the sentinel that keeps "no stream picture
 * yet" apart from "painted at page load" -- with a plain 0 the comparison
 * against a page clock that also starts at 0 reads as a fresh picture.
 *
 * A keyframe is always exempt: the host forces one when it deliberately hands
 * the picture back to tiles, and dropping that keyframe is what froze the page
 * until the window expired.
 */

/// How long a stream picture stays "fresh" enough to keep tiles off the
/// screen.
export const kStreamHoldTilesMs = 15_000

/// `lastStreamPaintAt` before any stream frame has been painted. Negative
/// infinity, not 0: the page clock is milliseconds since page load, so 0 is a
/// real moment for the first fifteen seconds.
export const kNeverPainted = Number.NEGATIVE_INFINITY

/// True when this tile frame would paint over a stream picture that is still
/// fresh.
///
/// @param preferredCodec the host's announced preference; `tiles` turns the
///        hold off entirely because tiles are what the page asked for.
/// @param keyframe whether this tile frame is a keyframe (always painted).
/// @param lastStreamPaintAtMs page-clock time of the last painted stream
///        picture, `kNeverPainted` when there was none.
/// @param nowMs page clock.
export function tilesHoldStream(
  preferredCodec: string,
  keyframe: boolean,
  lastStreamPaintAtMs: number,
  nowMs: number,
): boolean {
  if (preferredCodec === 'tiles' || keyframe) return false
  return nowMs - lastStreamPaintAtMs < kStreamHoldTilesMs
}

/**
 * Empty "nothing new, wait" heartbeats.
 *
 * When the host has no new capture it still answers with a FRAME carrying zero
 * tiles (codec bgra, `frame_seq = last_capture_seq`). It means "wait", not an
 * error: the last picture must stay on screen and the stream chain, keyframe
 * wait and dropped-frame counters must not move.
 */

/// True when a wire frame must be treated as a no-picture heartbeat rather
/// than a picture. Any stream-codec frame with no tiles is a heartbeat (there
/// is no byte to decode); a tile-codec frame is a heartbeat unless it is a
/// legacy keyframe, which the tile path already handles.
export function isWireFrameHeartbeat(
  frame: { tiles: readonly unknown[]; flags: number },
  keyframeFlag: number,
  streamCodec: boolean,
): boolean {
  if (frame.tiles.length !== 0) return false
  if (streamCodec) return true
  return (frame.flags & keyframeFlag) === 0
}

export interface EmptyFrameLiveness {
  /** Page-clock time a frame last arrived on the wire. */
  lastFrameResponseAt: number
  /** Page-clock time the pending video probe was sent, 0 when none. */
  videoProbeAt: number
  /** Number of no-tiles heartbeat frames accepted in this session. */
  emptyFrameCount: number
}

/// Liveness fields produced by one no-tiles heartbeat frame. Only these
/// fields move: the picture, stream reference chain, keyframe waits and
/// rejection/drop counters stay exactly as they were.
export function noteEmptyWireFrame(
  nowMs: number,
  previousCount: number,
): EmptyFrameLiveness {
  return {
    lastFrameResponseAt: nowMs,
    videoProbeAt: 0,
    emptyFrameCount: previousCount + 1,
  }
}
