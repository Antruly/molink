// Unit tests for the local clipboard read rules that feed `clipboard-sync`.
//
// Run with: npm test  (Node strips the TypeScript types of the imported module
// without a build step, same as the other lib tests).
import test from 'node:test'
import assert from 'node:assert/strict'

import { MAX_LOCAL_HTML_BYTES, pickClipboardHtml } from './shell-clipboard.ts'

test('a rich copy keeps its fragment next to the text', () => {
  const html = '<p><b>hello</b> world</p>'
  assert.equal(pickClipboardHtml('hello world', html), html)
})

test('a fragment without text is not sent', () => {
  // The host keys echo suppression on the text, and there is nothing to paste
  // as plain text; the fragment alone would be a clipboard entry no editor can
  // fall back to.
  assert.equal(pickClipboardHtml('', '<p>hello</p>'), '')
})

test('a plain copy carries no fragment', () => {
  assert.equal(pickClipboardHtml('hello', ''), '')
  assert.equal(pickClipboardHtml('hello', undefined), '')
  assert.equal(pickClipboardHtml('hello', null), '')
  assert.equal(pickClipboardHtml('hello', 42), '')
})

test('the cap is 512 KiB of UTF-8 bytes, inclusive', () => {
  const atLimit = 'a'.repeat(MAX_LOCAL_HTML_BYTES)
  assert.equal(pickClipboardHtml('a', atLimit), atLimit)
  const overLimit = 'a'.repeat(MAX_LOCAL_HTML_BYTES + 1)
  // Over the cap only the fragment is dropped: the text still travels.
  assert.equal(pickClipboardHtml('a', overLimit), '')
})

test('the cap counts bytes, not characters', () => {
  // 3 bytes per character: a third of the characters already hits the byte
  // cap, so a character-count check would let this through.
  const characters = MAX_LOCAL_HTML_BYTES / 3 + 1
  const fragment = '\u4e2d'.repeat(characters)
  assert.ok(fragment.length < MAX_LOCAL_HTML_BYTES)
  assert.equal(pickClipboardHtml('text', fragment), '')

  const underCap = '\u4e2d'.repeat(MAX_LOCAL_HTML_BYTES / 3 - 1)
  assert.equal(pickClipboardHtml('text', underCap), underCap)
})
