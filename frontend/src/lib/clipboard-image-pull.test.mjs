// Unit tests for the in-memory clipboard-image pull (a viewer page with no
// local core).
//
// Run with: npm test  (Node's built-in test runner; Node 24 strips the
// TypeScript types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  ImagePullBuffer,
  imageWriteFailure,
  imageWriteSupport,
  looksLikePng,
} from './clipboard-image-pull.ts'

test('an insecure page cannot write images even with every API present', () => {
  assert.equal(
    imageWriteSupport({ secureContext: false, clipboardItem: true, write: true }),
    'insecure',
  )
  assert.equal(
    imageWriteSupport({ secureContext: true, clipboardItem: false, write: true }),
    'unsupported',
  )
  assert.equal(
    imageWriteSupport({ secureContext: true, clipboardItem: true, write: false }),
    'unsupported',
  )
  assert.equal(
    imageWriteSupport({ secureContext: true, clipboardItem: true, write: true }),
    'ok',
  )
})

test('a refused write is named apart from a failed transfer', () => {
  const named = (name) => Object.assign(new Error(name), { name })
  assert.equal(imageWriteFailure(named('NotAllowedError')), 'remote_clipboard_browser_denied')
  assert.equal(imageWriteFailure(named('SecurityError')), 'remote_clipboard_browser_denied')
  assert.equal(imageWriteFailure(named('DataError')), 'remote_clipboard_failed')
  assert.equal(imageWriteFailure(new Error('boom')), 'remote_clipboard_failed')
  assert.equal(imageWriteFailure(undefined), 'remote_clipboard_failed')
  // The guard codes the writer throws before it touches the clipboard.
  assert.equal(
    imageWriteFailure(new Error('remote_clipboard_browser_insecure')),
    'remote_clipboard_browser_insecure',
  )
  assert.equal(
    imageWriteFailure(new Error('remote_clipboard_browser_unsupported')),
    'remote_clipboard_browser_unsupported',
  )
})

test('ranges must continue the stream at exactly the received byte count', () => {
  const buffer = new ImagePullBuffer(6)
  const a = new Uint8Array([1, 2])
  const b = new Uint8Array([3, 4])
  const c = new Uint8Array([5, 6])
  assert.equal(buffer.append(2, b), false, 'a range before the first one is a gap')
  assert.equal(buffer.append(0, a), true)
  assert.equal(buffer.append(0, a), false, 'a repeated range would duplicate bytes')
  assert.equal(buffer.append(1, b), false, 'an overlapping range is not a continuation')
  assert.equal(buffer.take(), null, 'a short stream is not a PNG')
  assert.equal(buffer.append(2, b), true)
  assert.equal(buffer.append(4, c), true)
  assert.equal(buffer.complete, true)
  assert.deepEqual([...buffer.take()], [1, 2, 3, 4, 5, 6])
})

test('a range that runs past the announced size fails instead of growing the PNG', () => {
  const buffer = new ImagePullBuffer(4)
  assert.equal(buffer.append(0, new Uint8Array([1, 2, 3])), true)
  assert.equal(buffer.append(3, new Uint8Array([4, 5])), false)
  assert.equal(buffer.complete, false)
  assert.equal(buffer.take(), null)
})

test('only the PNG signature counts as an image', () => {
  const png = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2])
  assert.equal(looksLikePng(png), true)
  assert.equal(looksLikePng(png.slice(0, 8)), true)
  assert.equal(looksLikePng(png.slice(0, 7)), false)
  assert.equal(
    looksLikePng(new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x00])),
    false,
    'a JPEG or a text file must not be pasted as an image',
  )
})

test('a zero-byte announcement has nothing to write', () => {
  const buffer = new ImagePullBuffer(0)
  assert.equal(buffer.complete, false)
  assert.equal(buffer.take(), null)
})
