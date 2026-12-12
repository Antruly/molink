// Capture-to-page latency samples.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  noteFrameAge,
  readFrameAges,
  resetFrameAges,
} from './frame-age.ts'

test('a sample is the page clock minus the host capture stamp', () => {
  resetFrameAges()
  noteFrameAge(1_000_050, 1_000_000_000) // captured at 1000.000 s, applied at 1000.050 s
  noteFrameAge(1_000_080.5, 1_000_000_000)
  const { samples } = readFrameAges()
  assert.equal(samples.length, 2)
  assert.equal(samples[0].atMs, 1_000_050)
  assert.equal(samples[0].ageMs, 50)
  assert.equal(samples[1].ageMs, 80.5)
})

test('a frame older than the capture stamp still reports a negative age', () => {
  // A page whose clock runs behind the host: the caller sees the raw value
  // instead of a silently clamped zero.
  resetFrameAges()
  noteFrameAge(999_900, 1_000_000_000)
  assert.equal(readFrameAges().samples[0].ageMs, -100)
})

test('clock-domain garbage is counted, not recorded', () => {
  resetFrameAges()
  noteFrameAge(1_000_000, 0) // packet without a capture stamp
  noteFrameAge(1_000_000, Number.NaN)
  noteFrameAge(Number.NaN, 1_000_000_000)
  noteFrameAge(1_000_000, 1_000_000) // 999 s: a clock step, not a frame delay
  const snapshot = readFrameAges()
  assert.equal(snapshot.samples.length, 0)
  assert.equal(snapshot.ignored, 4)
})

test('the buffer is a ring: the newest samples win and memory is bounded', () => {
  resetFrameAges()
  for (let i = 0; i < 5000; i += 1) {
    noteFrameAge(2_000_000 + i, 1_999_000_000 + i * 1000)
  }
  const { samples } = readFrameAges()
  assert.equal(samples.length, 2048)
  assert.equal(samples[samples.length - 1].atMs, 2_004_999)
  assert.equal(samples[0].atMs, 2_004_999 - 2047)
})

test('reading is a copy and resetting clears both counts', () => {
  resetFrameAges()
  noteFrameAge(1_000_010, 1_000_000_000)
  const snapshot = readFrameAges()
  snapshot.samples.push({ atMs: 0, ageMs: 0 })
  assert.equal(readFrameAges().samples.length, 1)
  noteFrameAge(0, 0)
  resetFrameAges()
  const cleared = readFrameAges()
  assert.equal(cleared.samples.length, 0)
  assert.equal(cleared.ignored, 0)
})
