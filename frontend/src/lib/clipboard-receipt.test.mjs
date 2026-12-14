// Unit tests for the clipboard receipt helpers (docs/protocol.md §4.5).
import assert from 'node:assert/strict'
import { test } from 'node:test'

import {
  clipboardReceiptNotice,
  clipboardReceiptOf,
} from './clipboard-receipt.ts'

test('a receipt keeps the byte counts the host sent', () => {
  const receipt = clipboardReceiptOf({
    text_bytes: 5,
    html_bytes: 31,
  })
  assert.equal(receipt.textBytes, 5)
  assert.equal(receipt.htmlBytes, 31)
  assert.equal(receipt.htmlDropped, '')
  assert.equal(clipboardReceiptNotice(receipt), '')
})

test('a dropped fragment names the cap it lost', () => {
  const receipt = clipboardReceiptOf({
    text_bytes: 16,
    html_bytes: 0,
    html_dropped: 'too_large',
  })
  assert.equal(receipt.textBytes, 16)
  assert.equal(receipt.htmlBytes, 0)
  assert.equal(receipt.htmlDropped, 'too_large')
  assert.equal(clipboardReceiptNotice(receipt), 'clipboardHtmlTooLarge')

  const plain = clipboardReceiptOf({ text_bytes: 3, html_dropped: 'no_rich_text' })
  assert.equal(clipboardReceiptNotice(plain), 'clipboardHtmlNoRichText')
})

test('an unknown drop reason is not turned into one of the known notices', () => {
  // A newer host may add a reason; the page must stay quiet instead of
  // guessing which cap it was.
  const receipt = clipboardReceiptOf({ text_bytes: 3, html_dropped: 'compressed' })
  assert.equal(receipt.htmlDropped, 'compressed')
  assert.equal(clipboardReceiptNotice(receipt), '')
})

test('missing or mistyped counts read as zero, never as negative', () => {
  const empty = clipboardReceiptOf({})
  assert.deepEqual(empty, { textBytes: 0, htmlBytes: 0, htmlDropped: '' })
  const strings = clipboardReceiptOf({
    text_bytes: '5',
    html_bytes: -1,
    html_dropped: 7,
  })
  assert.equal(strings.textBytes, 0)
  assert.equal(strings.htmlBytes, 0)
  assert.equal(strings.htmlDropped, '')
  const tiny = clipboardReceiptOf({ text_bytes: 0.7 })
  assert.equal(tiny.textBytes, 0)
})
