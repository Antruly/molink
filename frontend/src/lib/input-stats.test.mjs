// Input-injection backend as the stats card reads it.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { inputVerdict, inputChipHint } from './input-stats.ts'

test('a core without the block produces no row', () => {
  assert.equal(inputVerdict(undefined), null)
  assert.equal(inputVerdict(null), null)
})

test('a working backend keeps its name and says it is available', () => {
  const verdict = inputVerdict({ backend: 'x11-xtest', available: true })
  assert.deepEqual(verdict, {
    available: true,
    backend: 'x11-xtest',
    note: '',
  })
})

test('an unavailable backend carries the host reason', () => {
  const verdict = inputVerdict({
    backend: 'macos-cgevent',
    available: false,
    note: '  Accessibility permission missing  ',
  })
  assert.equal(verdict?.available, false)
  assert.equal(verdict?.backend, 'macos-cgevent')
  assert.equal(verdict?.note, 'Accessibility permission missing')
})

test('blank and non-string fields are dropped', () => {
  assert.deepEqual(inputVerdict({ backend: '  ', available: true }), {
    available: true,
    backend: '',
    note: '',
  })
  assert.deepEqual(
    inputVerdict({ backend: 7, available: 1, note: null }),
    { available: false, backend: '', note: '' },
  )
})

test('the home input chip names the backend the host reports', () => {
  assert.deepEqual(inputChipHint({ available: true, backend: ' xtest ' }), {
    kind: 'backend',
    value: 'xtest',
  })
  assert.deepEqual(
    inputChipHint({ available: true, backend: 'wayland-portal' }),
    { kind: 'backend', value: 'wayland-portal' },
  )
})

test('a working input host without a backend name leaves the chip plain', () => {
  assert.equal(inputChipHint({ available: true }), null)
  assert.equal(inputChipHint({ available: true, backend: '  ' }), null)
  // "none" is the host's placeholder for a missing backend, never a name.
  assert.equal(inputChipHint({ available: true, backend: 'none' }), null)
})

test('the home input chip explains why injection is unavailable', () => {
  assert.deepEqual(
    inputChipHint({
      available: false,
      backend: 'macos-cgevent',
      note: ' Accessibility permission missing ',
    }),
    { kind: 'note', value: 'Accessibility permission missing' },
  )
  assert.deepEqual(
    inputChipHint({
      available: false,
      backend: 'none',
      note: 'input disabled by configuration',
    }),
    { kind: 'note', value: 'input disabled by configuration' },
  )
})

test('no input block or no reason leaves the chip without a tooltip', () => {
  assert.equal(inputChipHint(undefined), null)
  assert.equal(inputChipHint(null), null)
  assert.equal(inputChipHint({ available: false }), null)
  assert.equal(inputChipHint({ available: false, backend: 'none' }), null)
  // A note on a working host is not a hint: the backend name wins, and
  // without one there is nothing to print.
  assert.equal(inputChipHint({ available: true, note: 'xtest grab' }), null)
})
