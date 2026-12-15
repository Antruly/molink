// Loopback audio state as the stats card reads it.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { audioVerdict, welcomeAudioNote } from './audio-stats.ts'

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

test('an available hub names the loopback backend when the core sends it', () => {
  const verdict = audioVerdict({ available: true, backend: ' pipewire ' })
  assert.equal(verdict?.backend, 'pipewire')
  assert.equal(audioVerdict({ available: true })?.backend, '')
  assert.equal(audioVerdict({ available: true, backend: 7 })?.backend, '')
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

test('a welcome with audio off carries its reason to the toolbar', () => {
  assert.equal(
    welcomeAudioNote({
      audio: false,
      audio_note: 'no sound server on this host',
    }),
    'no sound server on this host',
  )
})

test('a welcome with working audio never shows a reason', () => {
  assert.equal(
    welcomeAudioNote({ audio: true, audio_note: '48000 Hz, 2 ch, balanced' }),
    '',
  )
  assert.equal(welcomeAudioNote({ audio: true }), '')
})

test('an older core without the note stays silent instead of blank', () => {
  assert.equal(welcomeAudioNote({ audio: false }), '')
  assert.equal(welcomeAudioNote({ audio: false, audio_note: '  ' }), '')
  assert.equal(welcomeAudioNote({ audio: false, audio_note: 7 }), '')
  assert.equal(welcomeAudioNote(null), '')
  assert.equal(welcomeAudioNote(undefined), '')
})
