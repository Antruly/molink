import assert from 'node:assert/strict'
import test from 'node:test'

import { viewerAckCadence, viewerAckView } from './viewer-ack.ts'

test('an acknowledging viewer shows its unpainted pictures over the window', () => {
  assert.deepEqual(
    viewerAckView({
      frame_ack: true,
      inflight_frames: 2,
      ack_window: 3,
      ack_interval_ms: 130,
    }),
    { inflight: 2, window: 3, held: false },
  )
})

test('reaching the window is marked as held', () => {
  assert.deepEqual(
    viewerAckView({ frame_ack: true, inflight_frames: 3, ack_window: 3 }),
    { inflight: 3, window: 3, held: true },
  )
  // A narrowed window (slow painter) holds a single picture.
  assert.deepEqual(
    viewerAckView({
      frame_ack: true,
      inflight_frames: 1,
      ack_window: 1,
      ack_interval_ms: 900,
    }),
    { inflight: 1, window: 1, held: true },
  )
  assert.deepEqual(
    viewerAckView({ frame_ack: true, inflight_frames: 4, ack_window: 3 }),
    { inflight: 4, window: 3, held: true },
  )
})

test('a viewer with nothing unpainted hides the reading', () => {
  assert.equal(
    viewerAckView({ frame_ack: true, inflight_frames: 0, ack_window: 3 }),
    null,
  )
})

test('a viewer or core without frame acknowledgements hides the reading', () => {
  assert.equal(
    viewerAckView({ frame_ack: false, inflight_frames: 2, ack_window: 3 }),
    null,
  )
  assert.equal(
    viewerAckView({ inflight_frames: 2, ack_window: 3 }),
    null,
  )
  assert.equal(viewerAckView(null), null)
  assert.equal(viewerAckView(undefined), null)
})

test('readings without a window or with non-finite counts are hidden', () => {
  // Before the first acknowledgement the host reports inflight_frames but no
  // ack_window yet; there is no window to compare against.
  assert.equal(
    viewerAckView({ frame_ack: true, inflight_frames: 1 }),
    null,
  )
  assert.equal(
    viewerAckView({ frame_ack: true, inflight_frames: 1, ack_window: 0 }),
    null,
  )
  assert.equal(
    viewerAckView({
      frame_ack: true,
      inflight_frames: Number.NaN,
      ack_window: 3,
    }),
    null,
  )
  assert.equal(
    viewerAckView({
      frame_ack: true,
      inflight_frames: 2,
      ack_window: Number.POSITIVE_INFINITY,
    }),
    null,
  )
})

test('a measured acknowledgement cadence reports its interval, freshness and window', () => {
  assert.deepEqual(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: 130,
      ack_age_ms: 120,
      ack_window: 3,
    }),
    { intervalMs: 130, ageMs: 120, window: 3, lapsed: false },
  )
  // A slow painter's narrow window names the same interval that narrowed it.
  assert.deepEqual(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: 1000,
      ack_age_ms: 2200,
      ack_window: 1,
    }),
    { intervalMs: 1000, ageMs: 2200, window: 1, lapsed: false },
  )
})

test('an acknowledgement older than the stale window is marked lapsed', () => {
  assert.equal(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: 400,
      ack_age_ms: 3000,
      ack_window: 2,
    })?.lapsed,
    false,
  )
  assert.equal(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: 400,
      ack_age_ms: 3001,
      ack_window: 2,
    })?.lapsed,
    true,
  )
})

test('a cadence is hidden without acks, an interval or a window', () => {
  assert.equal(
    viewerAckCadence({
      frame_ack: false,
      ack_interval_ms: 130,
      ack_age_ms: 120,
      ack_window: 3,
    }),
    null,
  )
  assert.equal(
    viewerAckCadence({ frame_ack: true, ack_interval_ms: 0, ack_window: 3 }),
    null,
  )
  assert.equal(
    viewerAckCadence({ frame_ack: true, ack_interval_ms: 130, ack_window: 0 }),
    null,
  )
  assert.equal(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: Number.NaN,
      ack_window: 3,
    }),
    null,
  )
  assert.equal(viewerAckCadence(null), null)
  assert.equal(viewerAckCadence(undefined), null)
})

test('a missing ack age reads as just confirmed rather than lapsing', () => {
  assert.deepEqual(
    viewerAckCadence({
      frame_ack: true,
      ack_interval_ms: 130,
      ack_window: 3,
    }),
    { intervalMs: 130, ageMs: 0, window: 3, lapsed: false },
  )
})
