// Viewer state machine, 5 s slow-frame watermark, heartbeat timeout and
// cleanup resource helpers.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  ViewerStateTracker,
  heartbeatExpired,
  kHeartbeatTimeoutMs,
  kNoNewFrameWaitMs,
  kSlowFrameWatermarkMs,
  kSlowFrameWatermarkText,
  shouldShowSlowFrameWatermark,
} from './viewer-state.ts'
import { ViewerTimers, releaseDecoders } from './viewer-resources.ts'

test('30 s of empty heartbeats keep the viewer connected and waiting', () => {
  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(1_000)
  tracker.notePicture(2_000)
  assert.equal(tracker.state.phase, 'connected')
  assert.equal(tracker.state.activity, 'playing')
  // Host is idle/stopped: one empty "nothing new" frame per second for 30 s.
  for (let second = 1; second <= 30; second += 1) {
    const now = 2_000 + second * 1_000
    tracker.noteInbound(now)
    tracker.noteWaiting(now, 'empty')
    assert.equal(tracker.state.phase, 'connected')
    assert.equal(tracker.state.activity, 'waiting')
    // The last real picture timestamp never moves on empty frames.
    assert.equal(tracker.lastFrameAt, 2_000)
    assert.equal(tracker.lastFrameAt, tracker.state.lastFrameAtMs)
  }
  // Heartbeats kept arriving, so this is not a heartbeat timeout.
  assert.equal(tracker.heartbeatTimedOut(32_000), false)
  // And the picture watermark is shown (last picture was 30 s ago).
  assert.equal(tracker.state.watermark, true)
})

test('a new picture returns to playing and clears the watermark immediately', () => {
  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(0)
  tracker.notePicture(1_000)
  tracker.noteInbound(7_000)
  tracker.noteWaiting(7_000, 'empty')
  assert.equal(tracker.state.watermark, true)
  tracker.noteInbound(8_000)
  tracker.notePicture(8_000)
  assert.equal(tracker.state.phase, 'connected')
  assert.equal(tracker.state.activity, 'playing')
  assert.equal(tracker.state.watermark, false)
  // The next stretch is measured from this new picture, not from waiting.
  tracker.noteInbound(12_999)
  tracker.noteWaiting(12_999, 'empty')
  assert.equal(tracker.state.watermark, false)
  tracker.noteInbound(13_000)
  tracker.noteWaiting(13_000, 'empty')
  assert.equal(tracker.state.watermark, true)
})

test('watermark threshold is measured from the last frame and can be configured', () => {
  assert.equal(shouldShowSlowFrameWatermark(1_000, 5_999), false)
  assert.equal(shouldShowSlowFrameWatermark(1_000, 6_000), true)
  assert.equal(shouldShowSlowFrameWatermark(1_000, 9_000, 10_000), false)
  assert.equal(shouldShowSlowFrameWatermark(1_000, 11_000, 10_000), true)
  assert.equal(shouldShowSlowFrameWatermark(null, 99_000), false)
  assert.equal(kSlowFrameWatermarkMs, 5_000)
  assert.equal(
    kSlowFrameWatermarkText,
    '对方采样性能过低，建议降低画质或帧率',
  )

  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(0)
  tracker.notePicture(1_000)
  // Empty frames at 3 s do not trigger or reset the watermark.
  tracker.noteInbound(5_000)
  tracker.noteWaiting(5_000, 'empty')
  assert.equal(tracker.state.watermark, false)
  // The 5 s deadline after the picture (not after waiting started) fires.
  tracker.noteWatermarkDeadline(6_000)
  assert.equal(tracker.state.watermark, true)
  assert.equal(tracker.state.activity, 'waiting')
})

test('no inbound traffic for the heartbeat threshold disconnects with reason heartbeat', () => {
  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(1_000)
  tracker.notePicture(1_000)
  tracker.noteInbound(2_000)
  assert.equal(heartbeatExpired(2_000, 2_000 + kHeartbeatTimeoutMs - 1), false)
  assert.equal(heartbeatExpired(2_000, 2_000 + kHeartbeatTimeoutMs), true)
  assert.equal(tracker.heartbeatTimedOut(2_000 + kHeartbeatTimeoutMs - 1), false)
  assert.equal(tracker.heartbeatTimedOut(2_000 + kHeartbeatTimeoutMs), true)
  tracker.disconnect('heartbeat', 'no inbound traffic for 10 s')
  assert.deepEqual(tracker.state, {
    phase: 'disconnected',
    reason: 'heartbeat',
    detail: 'no inbound traffic for 10 s',
  })
})

test('transport close disconnects with reason closed', () => {
  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(100)
  tracker.disconnect('closed', 'closed (1006)')
  assert.equal(tracker.state.phase, 'disconnected')
  assert.equal(tracker.state.reason, 'closed')
})

test('stopSession cleanup clears every timer, closes decoders, and reconnects', () => {
  let nextId = 1
  const cleared = []
  const api = {
    setTimeout(callback, ms) {
      const id = nextId++
      activeTimeouts.set(id, { callback, ms })
      return id
    },
    clearTimeout(handle) {
      cleared.push(['timeout', handle])
      activeTimeouts.delete(handle)
    },
    setInterval(callback, ms) {
      const id = nextId++
      activeIntervals.set(id, { callback, ms })
      return id
    },
    clearInterval(handle) {
      cleared.push(['interval', handle])
      activeIntervals.delete(handle)
    },
  }
  const activeTimeouts = new Map()
  const activeIntervals = new Map()
  const timers = new ViewerTimers(api)
  timers.setTimeout(() => {}, 1_000)
  timers.setTimeout(() => {}, 2_000)
  timers.setInterval(() => {}, 3_000)
  assert.equal(timers.pendingCount, 3)
  assert.equal(timers.pendingTimeouts, 2)
  assert.equal(timers.pendingIntervals, 1)
  assert.equal(timers.clearAll(), 3)
  assert.equal(timers.pendingCount, 0)
  assert.equal(activeTimeouts.size, 0)
  assert.equal(activeIntervals.size, 0)
  // Idempotent second cleanup.
  assert.equal(timers.clearAll(), 0)

  // A closed decoder is detached; closing twice is harmless.
  const closed = []
  const result = releaseDecoders([
    { close: () => closed.push('h264') },
    { close: () => closed.push('vp9') },
    null,
    {
      close: () => {
        throw new Error('already closed')
      },
    },
  ])
  assert.deepEqual(closed, ['h264', 'vp9'])
  assert.deepEqual(result, { closed: 2, failed: 1, remaining: 0 })

  // After cleanup the state machine can start a fresh connection cleanly.
  const tracker = new ViewerStateTracker()
  tracker.startConnecting(0)
  tracker.connected(100)
  tracker.notePicture(200)
  tracker.idle()
  assert.equal(tracker.state.phase, 'idle')
  assert.equal(tracker.lastFrameAt, null)
  tracker.startConnecting(1_000)
  assert.equal(tracker.state.phase, 'connecting')
  tracker.connected(1_100)
  tracker.notePicture(1_200)
  assert.equal(tracker.state.phase, 'connected')
  assert.equal(tracker.state.activity, 'playing')
  assert.equal(tracker.lastFrameAt, 1_200)
  // Timers can be armed again after clearAll().
  timers.setTimeout(() => {}, 500)
  assert.equal(timers.pendingCount, 1)
})

test('cleanup metrics match the cleanup threshold constants', () => {
  // Same values the client documents for the UI/reconnect decisions.
  assert.equal(kHeartbeatTimeoutMs, 10_000)
  assert.equal(kSlowFrameWatermarkMs, 5_000)
  assert.equal(kNoNewFrameWaitMs, 1_500)
})
