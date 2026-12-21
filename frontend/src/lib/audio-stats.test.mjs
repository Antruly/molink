// Loopback audio state as the stats card reads it.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'

import {
  audioChipHint,
  audioFormatText,
  audioVerdict,
  statsAudioQuality,
  welcomeAudioBackend,
  welcomeAudioNote,
  welcomeAudioQuality,
} from './audio-stats.ts'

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

test('a welcome with working audio names the loopback backend to the toolbar', () => {
  assert.equal(
    welcomeAudioBackend({ audio: true, audio_backend: ' pulse ' }),
    'pulse',
  )
  assert.equal(
    welcomeAudioBackend({ audio: true, audio_backend: 'pipewire' }),
    'pipewire',
  )
})

test('a welcome with no audio never names a backend', () => {
  assert.equal(welcomeAudioBackend({ audio: false, audio_backend: 'pulse' }), '')
  assert.equal(welcomeAudioBackend({ audio: false }), '')
})

test('an older core or bad value leaves the backend empty', () => {
  assert.equal(welcomeAudioBackend({ audio: true }), '')
  assert.equal(welcomeAudioBackend({ audio: true, audio_backend: '  ' }), '')
  assert.equal(welcomeAudioBackend({ audio: true, audio_backend: 7 }), '')
  assert.equal(welcomeAudioBackend(null), '')
  assert.equal(welcomeAudioBackend(undefined), '')
})

test('both locales have the toolbar backend hint with its placeholder', () => {
  for (const file of ['zh-CN.json', 'en.json']) {
    const catalog = JSON.parse(
      readFileSync(new URL(`../locales/${file}`, import.meta.url), 'utf8'),
    )
    const hint = catalog.session.audioBackendHint
    assert.equal(typeof hint, 'string', `${file} has session.audioBackendHint`)
    assert.match(hint, /\{\{backend\}\}/, `${file} keeps {{backend}}`)
  }
})

test('a welcome with working audio names the host quality profile', () => {
  assert.equal(
    welcomeAudioQuality({ audio: true, audio_quality: 'high' }),
    'high',
  )
  assert.equal(
    welcomeAudioQuality({ audio: true, audio_quality: 'balanced' }),
    'balanced',
  )
  assert.equal(
    welcomeAudioQuality({ audio: true, audio_quality: 'low' }),
    'low',
  )
})

test('a welcome without audio or with an unknown profile names no quality', () => {
  assert.equal(welcomeAudioQuality({ audio: false, audio_quality: 'high' }), '')
  assert.equal(welcomeAudioQuality({ audio: true }), '')
  assert.equal(welcomeAudioQuality({ audio: true, audio_quality: 'ultra' }), '')
  assert.equal(welcomeAudioQuality({ audio: true, audio_quality: 7 }), '')
  assert.equal(welcomeAudioQuality(null), '')
  assert.equal(welcomeAudioQuality(undefined), '')
})

test('both locales have the toolbar quality hint with its placeholder', () => {
  for (const file of ['zh-CN.json', 'en.json']) {
    const catalog = JSON.parse(
      readFileSync(new URL(`../locales/${file}`, import.meta.url), 'utf8'),
    )
    const hint = catalog.session.audioQualityHint
    assert.equal(typeof hint, 'string', `${file} has session.audioQualityHint`)
    assert.match(hint, /\{\{quality\}\}/, `${file} keeps {{quality}}`)
  }
})

test('the home audio chip names the loopback backend when audio works', () => {
  assert.deepEqual(
    audioChipHint({ available: true, backend: ' pulse ' }),
    { kind: 'backend', value: 'pulse' },
  )
})

test('a working host without a backend name leaves the chip plain', () => {
  assert.equal(audioChipHint({ available: true }), null)
  assert.equal(audioChipHint({ available: true, backend: '  ' }), null)
})

test('the home audio chip explains a host without audio', () => {
  assert.deepEqual(
    audioChipHint({ available: false, note: ' no sound server on this host ' }),
    { kind: 'note', value: 'no sound server on this host' },
  )
})

test('no audio block or no reason leaves the chip without a tooltip', () => {
  assert.equal(audioChipHint(undefined), null)
  assert.equal(audioChipHint(null), null)
  assert.equal(audioChipHint({ available: false }), null)
  assert.equal(audioChipHint({ available: false, note: 7 }), null)
})

test('the stats card shows each quality profile the core reports', () => {
  assert.equal(statsAudioQuality('high'), 'high')
  assert.equal(statsAudioQuality('balanced'), 'balanced')
  assert.equal(statsAudioQuality('low'), 'low')
})

test('an older core without a profile leaves the stats row hidden', () => {
  assert.equal(statsAudioQuality(undefined), '')
  assert.equal(statsAudioQuality(null), '')
  assert.equal(statsAudioQuality(''), '')
  assert.equal(statsAudioQuality('ultra'), '')
  assert.equal(statsAudioQuality(7), '')
})

test('both locales name the stats audio quality row and its profiles', () => {
  for (const file of ['zh-CN.json', 'en.json']) {
    const catalog = JSON.parse(
      readFileSync(new URL(`../locales/${file}`, import.meta.url), 'utf8'),
    )
    for (const key of [
      'audioQuality',
      'audioQualityHigh',
      'audioQualityBalanced',
      'audioQualityLow',
    ]) {
      assert.equal(typeof catalog.stats[key], 'string', `${file} stats.${key}`)
      assert.notEqual(catalog.stats[key].trim(), '', `${file} stats.${key}`)
    }
  }
})

test('audioFormatText names the rate and channel layout both cards show', () => {
  assert.equal(audioFormatText(24000, 1, '单声道', '立体声'), '24 kHz · 单声道')
  assert.equal(audioFormatText(48000, 2, 'mono', 'stereo'), '48 kHz · stereo')
  assert.equal(audioFormatText(16000, 1, '单声道', '立体声'), '16 kHz · 单声道')
  assert.equal(audioFormatText(800, 2, 'mono', 'stereo'), '800 Hz · stereo')
  assert.equal(audioFormatText(24000, 4, 'mono', 'stereo'), '24 kHz · 4 ch')
})
