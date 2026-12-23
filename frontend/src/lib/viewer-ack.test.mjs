import assert from 'node:assert/strict'
import test from 'node:test'

import { viewerAckView } from './viewer-ack.ts'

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
