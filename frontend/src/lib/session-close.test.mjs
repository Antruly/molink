import assert from 'node:assert/strict'
import test from 'node:test'
import {
  ICE_FAILED_CLOSE_CODE,
  isIcePathFailure,
} from './session-close.ts'

test('the ICE close code is the application-private 4001', () => {
  assert.equal(ICE_FAILED_CLOSE_CODE, 4001)
})

test('the close code alone triggers the relay fallback', () => {
  // Hosts that send the code do not need a stable reason text.
  assert.equal(isIcePathFailure(4001, ''), true)
  assert.equal(isIcePathFailure(4001, 'anything'), true)
})

test('older hosts are still understood by their reason text', () => {
  assert.equal(isIcePathFailure(1001, 'ICE path failed'), true)
  assert.equal(isIcePathFailure(1001, '  ice PATH failed  '), true)
})

test('other closes never look like an ICE failure', () => {
  assert.equal(isIcePathFailure(1000, 'bye'), false)
  assert.equal(isIcePathFailure(1008, 'invalid token'), false)
  assert.equal(isIcePathFailure(1001, 'idle timeout'), false)
  assert.equal(isIcePathFailure(0, ''), false)
})
