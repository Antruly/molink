import assert from 'node:assert/strict'
import test from 'node:test'

import {
  captureBackendView,
  captureChipHint,
  captureKeyframesView,
  capturePathView,
} from './capture-stats.ts'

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

test('the backend row names the grabber, its hover, and a stopped loop', () => {
  assert.deepEqual(
    captureBackendView({
      available: true,
      backend: ' x11-shm ',
      running: true,
    }),
    {
      name: 'x11-shm',
      stopped: false,
      hint: { kind: 'backend', value: 'x11-shm' },
    },
  )
  assert.deepEqual(
    captureBackendView({
      available: true,
      backend: 'dxgi-duplication',
      running: false,
    }),
    {
      name: 'dxgi-duplication',
      stopped: true,
      hint: { kind: 'backend', value: 'dxgi-duplication' },
    },
  )
})

test('the backend row carries the fallback reason and hides on no name', () => {
  assert.deepEqual(
    captureBackendView({
      available: false,
      backend: 'synthetic',
      note: ' capture disabled by configuration ',
      running: true,
    }),
    {
      name: 'synthetic',
      stopped: false,
      hint: { kind: 'note', value: 'capture disabled by configuration' },
    },
  )
  // A core that predates `running` must not look stopped.
  assert.equal(
    captureBackendView({ available: true, backend: 'x11-shm' })?.stopped,
    false,
  )
  assert.equal(captureBackendView(undefined), null)
  assert.equal(captureBackendView(null), null)
  assert.equal(captureBackendView({ available: true, backend: '  ' }), null)
})

test('an x11 damage watch names the subscription and its counts', () => {
  assert.deepEqual(
    capturePathView({
      damage: 'xcb',
      full_grabs: 3,
      rect_grabs: 7,
      tile_scan: 6,
      tile_total: 135,
    }),
    {
      valueKey: 'stats.damageWatch',
      hintKey: 'stats.capturePathHint',
      hintParams: { full: 3, rect: 7, scan: 6, total: 135 },
    },
  )
})

test('a timer-only source names its polling and keeps the damage spread', () => {
  assert.deepEqual(
    capturePathView({
      damage: 'timer-only',
      full_grabs: 2,
      rect_grabs: 0,
      tile_scan: 12,
      tile_total: 135,
      damage_rects: 3,
      damage_area: 480000,
    }),
    {
      valueKey: 'stats.timerPoll',
      hintKey: 'stats.capturePathHint',
      hintParams: { full: 2, rect: 0, scan: 12, total: 135 },
      spread: { rects: 3, area: 480000 },
    },
  )
  // One rectangle needs no extra sentence: the hint already names it.
  assert.equal(capturePathView({ damage: 'xcb', damage_rects: 1 }).spread, undefined)
})

test('a dxgi source reports dirty rectangles without the x11 spread', () => {
  assert.deepEqual(
    capturePathView({
      damage: 'dxgi',
      full_grabs: 4,
      rect_grabs: 9,
      tile_scan: 20,
      tile_total: 64,
      damage_rects: 2,
      damage_area: 100,
    }),
    {
      valueKey: 'stats.dxgiRects',
      hintKey: 'stats.capturePathHintDxgi',
      hintParams: { full: 4, scan: 20, total: 64 },
    },
  )
})

test('a core without a change source hides the capture path row', () => {
  assert.equal(capturePathView(undefined), null)
  assert.equal(capturePathView(null), null)
  assert.equal(capturePathView({}), null)
  assert.equal(capturePathView({ damage: 'unknown' }), null)
})

test('the keyframes row counts keyframes over the published frames', () => {
  assert.deepEqual(captureKeyframesView({ frames: 58, keyframes: 3 }), {
    keyframes: 3,
    frames: 58,
  })
  // A host that published frames but never marked a keyframe still reports
  // the honest pair instead of hiding behind a dash.
  assert.deepEqual(captureKeyframesView({ frames: 12, keyframes: 0 }), {
    keyframes: 0,
    frames: 12,
  })
})

test('a host without frame counters or frames hides the keyframes row', () => {
  assert.equal(captureKeyframesView(undefined), null)
  assert.equal(captureKeyframesView(null), null)
  assert.equal(captureKeyframesView({}), null)
  assert.equal(captureKeyframesView({ frames: 12 }), null)
  assert.equal(captureKeyframesView({ frames: 0, keyframes: 0 }), null)
  assert.equal(captureKeyframesView({ keyframes: 3 }), null)
})
