// Tile-vs-stream hand-over.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  kNeverPainted,
  kStreamHoldTilesMs,
  tilesHoldStream,
} from './stream-tiles.ts'

test('a page that never painted a stream frame takes its first tiles', () => {
  // The page clock starts at 0 when the page loads; a session that connects a
  // second later must not look like "a stream picture is one second old".
  assert.equal(tilesHoldStream('auto', false, kNeverPainted, 1_000), false)
  assert.equal(tilesHoldStream('auto', false, kNeverPainted, 0), false)
  assert.equal(tilesHoldStream('h264', false, kNeverPainted, 14_000), false)
})

test('a fresh stream picture holds partial tiles off the screen', () => {
  assert.equal(tilesHoldStream('auto', false, 20_000, 20_100), true)
  assert.equal(tilesHoldStream('auto', false, 20_000, 30_000), true)
})

test('the hold ends with the window', () => {
  assert.equal(
    tilesHoldStream('auto', false, 20_000, 20_000 + kStreamHoldTilesMs),
    false,
  )
  assert.equal(
    tilesHoldStream('auto', false, 20_000, 20_000 + kStreamHoldTilesMs - 1),
    true,
  )
})

test('a tile keyframe is always painted', () => {
  // The host forces one when it hands the picture back to tiles; dropping it
  // kept the page frozen until the hold expired.
  assert.equal(tilesHoldStream('auto', true, 20_000, 20_050), false)
})

test('a tiles-preferring page is never held', () => {
  assert.equal(tilesHoldStream('tiles', false, 20_000, 20_050), false)
})
