// Input-injection backend as the stats card reads it.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { inputVerdict } from './input-stats.ts'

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
