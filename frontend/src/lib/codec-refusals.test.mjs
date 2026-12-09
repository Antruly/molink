// The advanced quality panel's encoder list: a codec the host said it has no
// encoder for must stay visible (marked) instead of vanishing from the menu,
// so the downgrade reads as the host's limit and not the viewer's.
import test from 'node:test'
import assert from 'node:assert/strict'

import { advancedCodecChoices } from './session-presets.ts'

test('a refused codec stays in the list, in documented order', () => {
  assert.deepEqual(
    advancedCodecChoices(['vp9', 'vp8', 'tiles'], ['av1', 'h264'], 'auto'),
    ['auto', 'av1', 'vp9', 'vp8', 'h264', 'tiles'],
  )
})

test('nothing refused keeps every advertised encoder, in documented order', () => {
  assert.deepEqual(
    advancedCodecChoices(['h264', 'vp9', 'tiles'], [], 'auto'),
    ['auto', 'vp9', 'h264', 'tiles'],
  )
})

test('an older host with no list still offers the documented encoders', () => {
  assert.deepEqual(
    advancedCodecChoices([], [], 'auto'),
    ['auto', 'av1', 'vp9', 'vp8', 'h264', 'tiles'],
  )
})

test('the stored per-device codec stays selectable even when unlisted', () => {
  assert.deepEqual(
    advancedCodecChoices(['vp9'], ['av1'], 'h264'),
    ['auto', 'av1', 'vp9', 'h264', 'tiles'],
  )
})

test('a refusal alone does not add modes as encoders', () => {
  assert.deepEqual(advancedCodecChoices(['tiles'], ['auto', 'tiles'], 'auto'), [
    'auto',
    'av1',
    'vp9',
    'vp8',
    'h264',
    'tiles',
  ])
})
