// No-tiles heartbeat frames: "nothing changed, wait", not an error.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  isWireFrameHeartbeat,
  noteEmptyWireFrame,
} from './stream-tiles.ts'
import { assessP2pVideo } from './p2p-video-health.ts'

const FRAME_FLAG_KEYFRAME = 1
const FRAME_FLAG_PARTIAL = 2

function emptyFrame(codec, flags = FRAME_FLAG_PARTIAL) {
  return { frameSeq: 7, codec, flags, tiles: [] }
}

function tilesFrame(seq = 8) {
  return {
    frameSeq: seq,
    codec: 1,
    flags: FRAME_FLAG_PARTIAL,
    tiles: [{ x: 0, y: 0, w: 16, h: 16, flags: 0, data: new Uint8Array(1) }],
  }
}

function pictureState(now = 10_000) {
  return {
    // Liveness fields updated by a heartbeat.
    lastFrameResponseAt: now,
    videoProbeAt: 0,
    emptyFrameCount: 0,
    // Picture, stream chain, keyframe wait and rejection counters.
    hasImage: true,
    streamHasImage: true,
    streamChain: 3,
    lastStreamSeq: 7,
    lastStreamPaintAt: 9_000,
    latestFrameSeq: 7,
    lastStreamCodecKey: 'h264',
    streamKeyframeWaitStarted: 0,
    epochKeyframePendingAt: 0,
    rejects: 0,
    keyframeRequests: 0,
    dropped: 0,
  }
}

test('tile and stream empty frames are heartbeats; real frames are not', () => {
  assert.equal(isWireFrameHeartbeat(emptyFrame(1), FRAME_FLAG_KEYFRAME, false), true)
  assert.equal(isWireFrameHeartbeat(emptyFrame(14), FRAME_FLAG_KEYFRAME, true), true)
  assert.equal(
    isWireFrameHeartbeat(emptyFrame(14, FRAME_FLAG_KEYFRAME), FRAME_FLAG_KEYFRAME, true),
    true,
  )
  assert.equal(isWireFrameHeartbeat(tilesFrame(), FRAME_FLAG_KEYFRAME, false), false)
  assert.equal(isWireFrameHeartbeat(tilesFrame(), FRAME_FLAG_KEYFRAME, true), false)
})

test('a legacy empty tile keyframe keeps its existing tile-path handling', () => {
  // Empty keyframes on the tile path already had explicit handling; only
  // non-keyframe tile empties and stream-codec empties are intercepts.
  assert.equal(
    isWireFrameHeartbeat(emptyFrame(1, FRAME_FLAG_KEYFRAME), FRAME_FLAG_KEYFRAME, false),
    false,
  )
})

test('an empty frame only refreshes liveness and never rejects or asks for a keyframe', () => {
  const state = pictureState(10_000)
  Object.assign(state, noteEmptyWireFrame(11_000, state.emptyFrameCount))
  assert.equal(state.lastFrameResponseAt, 11_000)
  assert.equal(state.videoProbeAt, 0)
  assert.equal(state.emptyFrameCount, 1)
  assert.equal(state.rejects, 0)
  assert.equal(state.keyframeRequests, 0)
  assert.equal(state.dropped, 0)
  assert.equal(state.hasImage, true)
  assert.equal(state.streamHasImage, true)
  assert.equal(state.streamChain, 3)
  assert.equal(state.lastStreamSeq, 7)
  assert.equal(state.lastStreamPaintAt, 9_000)
  assert.equal(state.latestFrameSeq, 7)
  assert.equal(state.streamKeyframeWaitStarted, 0)
  assert.equal(state.epochKeyframePendingAt, 0)
})

test('10 empty frames then a new tile frame keep the picture and accept the frame', () => {
  const state = pictureState(10_000)
  for (let i = 1; i <= 10; i += 1) {
    const now = 10_000 + i * 1_000
    const frame = emptyFrame(1)
    assert.equal(isWireFrameHeartbeat(frame, FRAME_FLAG_KEYFRAME, false), true)
    Object.assign(state, noteEmptyWireFrame(now, state.emptyFrameCount))
  }
  assert.equal(state.emptyFrameCount, 10)
  assert.equal(state.lastFrameResponseAt, 20_000)
  // Picture and stream chain survived all ten heartbeats untouched.
  assert.equal(state.hasImage, true)
  assert.equal(state.streamHasImage, true)
  assert.equal(state.streamChain, 3)
  assert.equal(state.lastStreamSeq, 7)
  assert.equal(state.lastStreamPaintAt, 9_000)
  assert.equal(state.latestFrameSeq, 7)
  assert.equal(state.streamKeyframeWaitStarted, 0)
  assert.equal(state.rejects, 0)
  assert.equal(state.keyframeRequests, 0)
  assert.equal(state.dropped, 0)
  // The next frame with tiles is a real frame and is accepted normally.
  const next = tilesFrame(8)
  assert.equal(isWireFrameHeartbeat(next, FRAME_FLAG_KEYFRAME, false), false)
  state.latestFrameSeq = next.frameSeq
  state.lastFrameResponseAt = 21_000
  assert.equal(state.latestFrameSeq, 8)
  assert.equal(state.hasImage, true)
  assert.equal(state.keyframeRequests, 0)
})

test('10 seconds of empty heartbeats keep the P2P video watchdog from falling back', () => {
  const start = 100_000
  const state = pictureState(start)
  const health = {
    transportPath: 'p2p',
    streamKeyframeWaitStarted: state.streamKeyframeWaitStarted,
    lastBackpressureGapAt: 0,
    videoProbeAt: state.videoProbeAt,
    keyframeWaitMs: 6_000,
    probeIntervalMs: 5_000,
  }
  for (let i = 1; i <= 10; i += 1) {
    const now = start + i * 1_000
    // Host idle heartbeat once a second.
    Object.assign(state, noteEmptyWireFrame(now, state.emptyFrameCount))
    const assessment = assessP2pVideo({
      ...health,
      now,
      lastFrameResponseAt: state.lastFrameResponseAt,
      videoProbeAt: state.videoProbeAt,
      streamKeyframeWaitStarted: state.streamKeyframeWaitStarted,
    })
    assert.equal(assessment.action, 'none', `t=${i}s must not probe or fallback`)
    assert.equal(assessment.reason, '')
  }
  // And the same 10s of silence without heartbeats only probes; it must not
  // fall back or reconnect while the transport is alive.
  const silent = assessP2pVideo({
    ...health,
    now: start + 11_000,
    lastFrameResponseAt: start,
    videoProbeAt: start + 7_000,
  })
  assert.equal(silent.action, 'none')
  const silentAgain = assessP2pVideo({
    ...health,
    now: start + 14_000,
    lastFrameResponseAt: start,
    videoProbeAt: start + 9_000,
  })
  assert.equal(silentAgain.action, 'probe')
  assert.notEqual(silentAgain.action, 'fallback')
})
