// Which player a session builds from the host's welcome.
//
// The host only sends Opus to a viewer that advertised `audio.opus`, so the
// page's choice and the host's answer have to agree: a page that picks the Opus
// player without a decoder would play silence, and a page that advertises Opus
// but keeps the PCM player would feed 80-byte packets into an AudioBuffer.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  OpusPlayer,
  PcmPlayer,
  createAudioPlayer,
  opusDecodingAvailable,
} from './audio.ts'

const format = { sampleRate: 24000, channels: 1 }

test('a host that names opus gets the Opus player', () => {
  const saved = globalThis.AudioDecoder
  globalThis.AudioDecoder = function AudioDecoder() {}
  try {
    assert.equal(opusDecodingAvailable(), true)
    const player = createAudioPlayer({ ...format, codec: 'opus' })
    assert.ok(player instanceof OpusPlayer)
  } finally {
    globalThis.AudioDecoder = saved
  }
})

test('without a decoder the page stays on PCM even when the host offered opus', () => {
  const saved = globalThis.AudioDecoder
  delete globalThis.AudioDecoder
  try {
    assert.equal(opusDecodingAvailable(), false)
    const player = createAudioPlayer({ ...format, codec: 'opus' })
    assert.ok(player instanceof PcmPlayer)
  } finally {
    globalThis.AudioDecoder = saved
  }
})

test('pcm, missing and unknown codecs all keep the PCM player', () => {
  const saved = globalThis.AudioDecoder
  globalThis.AudioDecoder = function AudioDecoder() {}
  try {
    for (const codec of ['pcm', undefined, '', 'aac']) {
      const player = createAudioPlayer({ ...format, codec })
      assert.ok(player instanceof PcmPlayer, `codec ${String(codec)}`)
    }
  } finally {
    globalThis.AudioDecoder = saved
  }
})
