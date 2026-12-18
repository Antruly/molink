import test from 'node:test'
import assert from 'node:assert/strict'

import { AUDIO_QUALITY_OPTIONS, currentAudioQuality } from './audio-quality.ts'

test('currentAudioQuality keeps the three accepted profiles', () => {
  assert.equal(currentAudioQuality({ audio_quality: 'high' }), 'high')
  assert.equal(currentAudioQuality({ audio_quality: 'balanced' }), 'balanced')
  assert.equal(currentAudioQuality({ audio_quality: 'low' }), 'low')
})

test('currentAudioQuality falls back to balanced for missing or unknown values', () => {
  assert.equal(currentAudioQuality(undefined), 'balanced')
  assert.equal(currentAudioQuality(null), 'balanced')
  assert.equal(currentAudioQuality({}), 'balanced')
  assert.equal(currentAudioQuality({ audio_quality: 'ultra' }), 'balanced')
})

test('AUDIO_QUALITY_OPTIONS lists each profile once in a stable order', () => {
  assert.deepEqual(
    AUDIO_QUALITY_OPTIONS.map((option) => option.value),
    ['high', 'balanced', 'low'],
  )
  assert.equal(new Set(AUDIO_QUALITY_OPTIONS.map((o) => o.labelKey)).size, 3)
})
