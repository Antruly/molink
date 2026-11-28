// Tile decompression used by the viewer and its capability gate.
//
// Run with: npm test (Node strips the TypeScript types of the imported module).
import assert from 'node:assert/strict'
import test from 'node:test'
import { deflateRawSync, deflateSync } from 'node:zlib'

import { inflateTile, tileDeflateCapable } from './tile-deflate.ts'

const kSample = new TextEncoder().encode(
  'molink tile deflate: a desktop window, a font, a gradient. '.repeat(40),
)

test('a zlib-wrapped tile (the host send path) inflates exactly', async () => {
  const compressed = new Uint8Array(deflateSync(kSample))
  const out = await inflateTile(compressed)
  assert.deepEqual(out, kSample)
})

test('a raw-deflate tile still inflates through the fallback', async () => {
  // Older/native producers emit raw deflate; the header check picks the
  // wrapper, and the second attempt must recover from a wrong guess.
  const compressed = new Uint8Array(deflateRawSync(kSample))
  const out = await inflateTile(compressed)
  assert.deepEqual(out, kSample)
})

test('an empty tile is an error, not a silently blank picture', async () => {
  await assert.rejects(() => inflateTile(new Uint8Array(0)), /empty compressed tile/)
})

test('the capability is false without DecompressionStream, so the host sends raw', async () => {
  assert.equal(tileDeflateCapable(), true)
  const saved = globalThis.DecompressionStream
  // A viewer that cannot inflate must not advertise `tile_deflate`; the host
  // then takes its unchanged raw path. The local guard is the last resort.
  // @ts-expect-error - deliberately removing the global for the fallback test.
  delete globalThis.DecompressionStream
  try {
    assert.equal(tileDeflateCapable(), false)
    await assert.rejects(
      () => inflateTile(new Uint8Array(deflateSync(kSample))),
      /DecompressionStream is unavailable/,
    )
  } finally {
    globalThis.DecompressionStream = saved
  }
  assert.equal(tileDeflateCapable(), true)
})
