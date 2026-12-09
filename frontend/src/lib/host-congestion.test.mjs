// A session line says "congested" only when the core's own counters justify
// it: a lost frame is not the same as a full window, and an older core that
// does not report the fields must not look broken.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  BACKLOG_WARN_BYTES,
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

test('a viewer that stopped losing frames is no longer congested', () => {
  // The lifetime counter keeps the frames it lost during one stutter; the
  // host's windowed rate is what says they are not still being lost.
  assert.equal(
    sessionPressure({ egress_drops: 40, drop_rate_per_min: 0 }),
    'ok',
  )
  assert.equal(
    sessionPressure({
      egress_drops: 40,
      drop_rate_per_min: 0,
      control_backlog_bytes: 64,
    }),
    'control',
  )
})

test('a live drop rate outranks a backlog even though the total is small', () => {
  assert.equal(
    sessionPressure({
      egress_drops: 3,
      drop_rate_per_min: 120,
      backlog_bytes: 4 * BACKLOG_WARN_BYTES,
      control_backlog_bytes: 64,
    }),
    'drops',
  )
})
