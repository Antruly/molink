// Loopback audio state as the stats card reads it.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { audioVerdict } from './audio-stats.ts'

test('a core without the block produces no row', () => {
  assert.equal(audioVerdict(undefined), null)
  assert.equal(audioVerdict(null), null)
})

test('an available hub is not off', () => {
  const verdict = audioVerdict({ available: true })
  assert.equal(verdict?.available, true)
  assert.equal(verdict?.off, false)
  assert.equal(verdict?.note, '')
})

test('an unavailable hub carries the reason as its note', () => {
  const verdict = audioVerdict({
    available: false,
    note: 'no default output to record: Connection refused',
  })
  assert.equal(verdict?.available, false)
  assert.equal(verdict?.off, true)
  assert.equal(verdict?.note, 'no default output to record: Connection refused')
})

test('an older core without a note is still off, just silent', () => {
  const verdict = audioVerdict({ available: false })
  assert.equal(verdict?.off, true)
  assert.equal(verdict?.note, '')
})

test('a non-string or blank note is dropped instead of printed', () => {
  assert.equal(
    audioVerdict({ available: false, note: '  ' })?.note,
    '',
  )
  assert.equal(
    audioVerdict({ available: false, note: 7 })?.note,
    '',
  )
})
