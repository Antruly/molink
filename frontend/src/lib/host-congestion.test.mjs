// A session line says "congested" only when the core's own counters justify
// it: a lost frame is not the same as a full window, and an older core that
// does not report the fields must not look broken.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  BACKLOG_WARN_BYTES,
  VIEWER_STALE_MS,
  sessionDropTrend,
  sessionPressure,
  sessionPressureCounts,
  sessionPressureNote,
  sessionStale,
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

test('an idle session has no pressure counts to print', () => {
  assert.equal(
    sessionPressureCounts({
      egress_drops: 0,
      backlog_bytes: 0,
      control_backlog_bytes: 0,
    }),
    null,
  )
  assert.equal(sessionPressureCounts({}), null)
})

test('a core feeding a non-finite count is not printed as NaN', () => {
  assert.equal(
    sessionPressureCounts({ egress_drops: Number.NaN, backlog_bytes: undefined }),
    null,
  )
})

test('pressure counts keep the three numbers apart and round queue KiB', () => {
  assert.deepEqual(
    sessionPressureCounts({
      egress_drops: 3,
      backlog_bytes: 600 * 1024,
      control_backlog_bytes: 64,
    }),
    { drops: 3, queueKiB: 600, control: 64 },
  )
  assert.deepEqual(
    sessionPressureCounts({ backlog_bytes: 511 }),
    { drops: 0, queueKiB: 0, control: 0 },
  )
  assert.deepEqual(
    sessionPressureCounts({ control_backlog_bytes: 12 }),
    { drops: 0, queueKiB: 0, control: 12 },
  )
})

test('a viewer is stale only after its last health sample is older than six seconds', () => {
  assert.equal(VIEWER_STALE_MS, 6000)
  assert.equal(sessionStale(undefined), false)
  assert.equal(sessionStale(0), false)
  assert.equal(sessionStale(VIEWER_STALE_MS), false)
  assert.equal(sessionStale(VIEWER_STALE_MS + 1), true)
  assert.equal(sessionStale(Number.NaN), false)
})

test('the pressure note names the highest-ranked problem in the shared words', () => {
  assert.equal(sessionPressureNote({}), null)
  assert.equal(
    sessionPressureNote({ backlog_bytes: BACKLOG_WARN_BYTES - 1 }),
    null,
  )
  assert.deepEqual(
    sessionPressureNote({
      egress_drops: 3,
      drop_rate_per_min: 120,
      backlog_bytes: 4 * BACKLOG_WARN_BYTES,
      control_backlog_bytes: 64,
    }),
    { level: 'drops', key: 'stats.pressureDropRate', params: { value: 120 } },
  )
  assert.deepEqual(sessionPressureNote({ egress_drops: 4 }), {
    level: 'drops',
    key: 'stats.pressureDrops',
    params: { value: 4 },
  })
  assert.deepEqual(
    sessionPressureNote({ backlog_bytes: 4 * BACKLOG_WARN_BYTES, control_backlog_bytes: 64 }),
    { level: 'control', key: 'stats.pressureControl', params: { value: 64 } },
  )
  assert.deepEqual(sessionPressureNote({ backlog_bytes: 600 * 1024 }), {
    level: 'queue',
    key: 'stats.pressureQueue',
    params: { value: 600 },
  })
  // A settled lifetime count is no longer pressure, so no note is printed.
  assert.equal(
    sessionPressureNote({ egress_drops: 40, drop_rate_per_min: 0 }),
    null,
  )
})

test('the drop trend narrates the windowed rate only once frames were lost', () => {
  assert.equal(sessionDropTrend({}), null)
  assert.equal(sessionDropTrend({ egress_drops: 0, drop_rate_per_min: 120 }), null)
  assert.equal(sessionDropTrend({ egress_drops: 3 }), null)
  assert.equal(sessionDropTrend({ egress_drops: 3, drop_rate_per_min: Number.NaN }), null)
  assert.deepEqual(
    sessionDropTrend({ egress_drops: 3, drop_rate_per_min: 120 }),
    { rate: 120 },
  )
  assert.equal(sessionDropTrend({ egress_drops: 40, drop_rate_per_min: 0 }), 'settled')
})
