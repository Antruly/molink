// Clipboard results as the stats card reads them.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { clipboardVerdict } from './clipboard-stats.ts'

test('a core without the block produces no row', () => {
  assert.equal(clipboardVerdict(undefined), null)
  assert.equal(clipboardVerdict(null), null)
})

test('counters at zero stay a row, because the host does have a clipboard', () => {
  const verdict = clipboardVerdict({
    available: true,
    backend: 'x11-selection',
    rich_text: true,
    disabled: false,
  })
  assert.notEqual(verdict, null)
  assert.equal(verdict?.applied, 0)
  assert.equal(verdict?.rich, 0)
  assert.equal(verdict?.dropped, 0)
  assert.equal(verdict?.richCapable, true)
  assert.equal(verdict?.off, false)
})

test('the rich subset is reported next to the total', () => {
  const verdict = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 7,
    applied_rich: 3,
  })
  assert.equal(verdict?.applied, 7)
  assert.equal(verdict?.rich, 3)
})

test('both drop reasons add up, so "formatting lost" has one number', () => {
  const verdict = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 5,
    applied_rich: 1,
    html_dropped_too_large: 2,
    html_dropped_no_rich_text: 2,
  })
  assert.equal(verdict?.large, 2)
  assert.equal(verdict?.plain, 2)
  assert.equal(verdict?.dropped, 4)
})

test('a backend that cannot publish html says so before any copy arrives', () => {
  const verdict = clipboardVerdict({
    available: true,
    rich_text: false,
    applied: 2,
    applied_rich: 0,
  })
  assert.equal(verdict?.richCapable, false)
})

test('no backend and a disabled channel both read as off', () => {
  assert.equal(clipboardVerdict({ available: false })?.off, true)
  assert.equal(clipboardVerdict({ available: true, disabled: true })?.off, true)
  assert.equal(clipboardVerdict({ available: true, disabled: false })?.off, false)
})

test('missing or malformed counters count as zero instead of NaN', () => {
  const verdict = clipboardVerdict({
    applied: Number.NaN,
    applied_rich: -3,
    html_dropped_too_large: undefined,
  })
  assert.equal(verdict?.applied, 0)
  assert.equal(verdict?.rich, 0)
  assert.equal(verdict?.large, 0)
  assert.equal(verdict?.dropped, 0)
})
