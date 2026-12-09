// A session line says "congested" only when the core's own counters justify
// it: a lost frame is not the same as a full window, and an older core that
// does not report the fields must not look broken.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  BACKLOG_WARN_BYTES,
  appendPressureSample,
  dropRatePerMinute,
  sessionPressure,
} from './host-congestion.ts'

test('an idle session has no pressure', () => {
  assert.equal(
    sessionPressure({ egress_drops: 0, backlog_bytes: 0, control_backlog_bytes: 0 }),
    'ok',
  )
})

test('a core that does not report the fields is not marked congested', () => {
  assert.equal(sessionPressure({}), 'ok')
  assert.equal(sessionPressure({ backlog_bytes: undefined }), 'ok')
})

test('a backlog below the warn threshold is the normal in-flight window', () => {
  assert.equal(sessionPressure({ backlog_bytes: BACKLOG_WARN_BYTES - 1 }), 'ok')
  assert.equal(sessionPressure({ backlog_bytes: BACKLOG_WARN_BYTES }), 'queue')
})

test('dropped frames outrank a backlog, because they cannot be recovered', () => {
  assert.equal(
    sessionPressure({
      egress_drops: 3,
      backlog_bytes: 4 * BACKLOG_WARN_BYTES,
      control_backlog_bytes: 64,
    }),
    'drops',
  )
})

test('a control backlog outranks a video backlog, because it delays input replies', () => {
  assert.equal(
    sessionPressure({
      backlog_bytes: 4 * BACKLOG_WARN_BYTES,
      control_backlog_bytes: 64,
    }),
    'control',
  )
})

test('the sample window keeps ten seconds and always keeps the newest reading', () => {
  const kept = appendPressureSample(
    [
      { drops: 1, at: 1000 },
      { drops: 2, at: 9000 },
      { drops: 3, at: 12_000 },
    ],
    { drops: 4, at: 15_000 },
    10_000,
  )
  assert.deepEqual(
    kept.map((entry) => entry.drops),
    [2, 3, 4],
  )
})

test('a single reading is not a rate', () => {
  assert.equal(dropRatePerMinute([]), null)
  assert.equal(dropRatePerMinute([{ drops: 10, at: 5000 }]), null)
})

test('a window shorter than a second is not a rate', () => {
  assert.equal(
    dropRatePerMinute([
      { drops: 10, at: 5000 },
      { drops: 12, at: 5500 },
    ]),
    null,
  )
})

test('a rate is frames per minute across the samples', () => {
  // 4 frames in 10 s = 24 frames a minute.
  assert.equal(
    dropRatePerMinute([
      { drops: 100, at: 0 },
      { drops: 104, at: 10_000 },
    ]),
    24,
  )
})

test('a flat counter over a real window reads as zero, not as a crisis', () => {
  assert.equal(
    dropRatePerMinute([
      { drops: 40, at: 0 },
      { drops: 40, at: 8000 },
    ]),
    0,
  )
})

test('a counter that went backwards yields no rate', () => {
  assert.equal(
    dropRatePerMinute([
      { drops: 40, at: 0 },
      { drops: 1, at: 8000 },
    ]),
    null,
  )
})
