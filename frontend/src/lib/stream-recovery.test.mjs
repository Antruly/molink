// The first delta of a stream chain must ask for a keyframe immediately; the
// 300 ms throttle may only swallow repeats inside that same chain.
import test from 'node:test'
import assert from 'node:assert/strict'

import { shouldForceMissingStreamRequest } from './stream-recovery.ts'

test('the first missing-keyframe report of a chain forces a request', () => {
  assert.equal(
    shouldForceMissingStreamRequest(4, -1),
    true,
    'a fresh chain bypasses the throttle',
  )
  assert.equal(
    shouldForceMissingStreamRequest(4, 4),
    false,
    'a repeat in the same chain uses the throttle',
  )
  assert.equal(
    shouldForceMissingStreamRequest(5, 4),
    true,
    'a re-anchored or given-up chain asks again immediately',
  )
})
