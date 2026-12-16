import assert from 'node:assert/strict'
import test from 'node:test'

import { captureChipHint } from './capture-stats.ts'

test('the home screen chip names the backend the host reports', () => {
  assert.deepEqual(captureChipHint({ available: true, backend: ' x11-shm ' }), {
    kind: 'backend',
    value: 'x11-shm',
  })
  assert.deepEqual(
    captureChipHint({ available: true, backend: 'dxgi-duplication' }),
    { kind: 'backend', value: 'dxgi-duplication' },
  )
})

test('a working capture host without a backend name leaves the chip plain', () => {
  assert.equal(captureChipHint({ available: true }), null)
  assert.equal(captureChipHint({ available: true, backend: '  ' }), null)
  // "none" is the host's placeholder for a missing backend, never a name.
  assert.equal(captureChipHint({ available: true, backend: 'none' }), null)
})

test('the home screen chip explains why capture fell back', () => {
  assert.deepEqual(
    captureChipHint({
      available: false,
      backend: 'synthetic',
      note: ' capture disabled by configuration ',
    }),
    { kind: 'note', value: 'capture disabled by configuration' },
  )
  assert.deepEqual(
    captureChipHint({
      available: false,
      backend: 'synthetic',
      note: 'screen recording permission not granted',
    }),
    { kind: 'note', value: 'screen recording permission not granted' },
  )
})

test('no capture block or no reason leaves the chip without a tooltip', () => {
  assert.equal(captureChipHint(undefined), null)
  assert.equal(captureChipHint(null), null)
  assert.equal(captureChipHint({ available: false }), null)
  assert.equal(captureChipHint({ available: false, backend: 'none' }), null)
  // A note on a working host is not a hint: the backend name wins, and
  // without one there is nothing to print.
  assert.equal(captureChipHint({ available: true, note: 'x11 grab' }), null)
})
