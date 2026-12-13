// The host's capture verdict as a viewer sees it: only `stalled` is actionable,
// and an old host sends nothing at all. The names are the ones the core prints,
// so an unexpected string must not be treated as a stall.
import test from 'node:test'
import assert from 'node:assert/strict'

import { hostCaptureStalled } from './capture-liveness.ts'

test('stalled is the only verdict a viewer acts on', () => {
  assert.equal(hostCaptureStalled('stalled'), true)
  for (const state of ['live', 'idle', 'paused', 'unknown']) {
    assert.equal(hostCaptureStalled(state), false, `${state} is not a stall`)
  }
})

test('a host that does not report liveness is not a stall', () => {
  assert.equal(hostCaptureStalled(undefined), false)
  assert.equal(hostCaptureStalled(null), false)
  assert.equal(hostCaptureStalled(''), false)
})

test('unknown strings never raise the warning', () => {
  assert.equal(hostCaptureStalled('Stalled'), false)
  assert.equal(hostCaptureStalled(' stall'), false)
  assert.equal(hostCaptureStalled('capture-stalled'), false)
})
