/**
 * Stream-chain repair helpers.
 *
 * A low-delay stream frame only decodes on top of the previous picture, so a
 * viewer that has not painted its keyframe yet can only reject every delta it
 * receives. The regular request throttle exists to keep a broken decoder from
 * turning the host into a keyframe pump, but it must not swallow the *first*
 * repair request of a chain: that is the join, the codec switch, or the lost
 * keyframe the viewer is actually waiting for.
 */

/**
 * True when a missing-keyframe report belongs to a chain that has not asked
 * yet. The caller passes the current `streamChain` and the chain it last
 * forced a request for; every new chain (a keyframe re-anchor, a codec switch
 * or a given-up gap) gets exactly one immediate request, and repeats inside
 * the same chain go through the normal throttle.
 */
export function shouldForceMissingStreamRequest(
  chain: number,
  lastForcedChain: number,
): boolean {
  return chain !== lastForcedChain
}
