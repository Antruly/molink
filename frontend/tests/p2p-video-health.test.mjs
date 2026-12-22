import assert from 'node:assert/strict'
import test from 'node:test'
import {
  assessP2pVideo,
  kBackpressureGapFreshMs,
} from '../src/lib/p2p-video-health.ts'

const waitMs = 6000
const probeIntervalMs = 3000

function health(overrides = {}) {
  return {
    now: 100_000,
    transportPath: 'p2p',
    streamKeyframeWaitStarted: 0,
    lastBackpressureGapAt: 0,
    lastFrameResponseAt: 100_000,
    videoProbeAt: 0,
    keyframeWaitMs: waitMs,
    probeIntervalMs,
    ...overrides,
  }
}

test('a fresh host backpressure notice suppresses probing', () => {
  const assessment = assessP2pVideo(
    health({
      lastFrameResponseAt: 0,
      videoProbeAt: 50_000,
      lastBackpressureGapAt: 100_000 - 500,
    }),
  )
  assert.deepEqual(assessment, { action: 'none', reason: '' })
})

test('a quiet link probes once, repeats probes, and never falls back or reconnects', () => {
  const quiet = health({ lastFrameResponseAt: 0 })
  assert.deepEqual(assessP2pVideo(quiet), { action: 'probe', reason: '' })
  assert.deepEqual(
    assessP2pVideo({ ...quiet, videoProbeAt: 100_000 - 1_000 }),
    { action: 'none', reason: '' },
  )
  assert.deepEqual(
    assessP2pVideo({ ...quiet, videoProbeAt: 100_000 - probeIntervalMs }),
    { action: 'probe', reason: '' },
  )
})

test('a long keyframe wait does not force a P2P fallback', () => {
  // Paused capture / waiting keyframe is connected.waiting, not a path fault.
  const assessment = assessP2pVideo(
    health({
      streamKeyframeWaitStarted: 100_000 - waitMs - 60_000,
      lastBackpressureGapAt: 100_000 - kBackpressureGapFreshMs - 1,
      lastFrameResponseAt: 100_000 - 60_000,
      videoProbeAt: 100_000 - probeIntervalMs,
    }),
  )
  assert.equal(assessment.action, 'probe')
})

test('the relay path is never assessed for a P2P probe', () => {
  assert.deepEqual(assessP2pVideo(health({ transportPath: 'relay' })), {
    action: 'none',
    reason: '',
  })
})
