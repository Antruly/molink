// Clipboard results as the stats card reads them.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step).
import test from 'node:test'
import assert from 'node:assert/strict'

import { clipboardVerdict, clipboardChipHint } from './clipboard-stats.ts'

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

test('the host reason for an off clipboard is carried, not invented', () => {
  const off = clipboardVerdict({
    available: false,
    disabled: true,
    note: '  clipboard sync disabled by configuration  ',
  })
  assert.equal(off?.off, true)
  assert.equal(off?.note, 'clipboard sync disabled by configuration')
  // A core that predates the field has no note; the card falls back to its
  // generic sentence instead of printing an empty tooltip.
  assert.equal(clipboardVerdict({ available: false })?.note, '')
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

test('a copy made on this host is counted in the other direction', () => {
  const verdict = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 4,
    applied_rich: 2,
    announced: 6,
    announced_rich: 3,
    announced_unrouted: 2,
  })
  assert.equal(verdict?.outKnown, true)
  assert.equal(verdict?.announced, 6)
  assert.equal(verdict?.announcedRich, 3)
  assert.equal(verdict?.announcedUnrouted, 2)
  // The two directions are separate totals; one must not be added to the other.
  assert.equal(verdict?.applied, 4)
  assert.equal(verdict?.rich, 2)
})

test('no copy sent yet is a zero row, an old core is no row at all', () => {
  // 0.12.343 and later report the fields; zero copies is a fact.
  const fresh = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 0,
    announced: 0,
    announced_rich: 0,
    announced_unrouted: 0,
  })
  assert.equal(fresh?.outKnown, true)
  assert.equal(fresh?.announced, 0)

  // A core that predates the outgoing counters reports the block without them;
  // printing 0 would claim "nothing was ever copied here", which is unknowable.
  const older = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 2,
    applied_rich: 1,
  })
  assert.equal(older?.outKnown, false)
  assert.equal(older?.announced, 0)
})

test('pictures are their own totals, not part of the text counts', () => {
  const verdict = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 4,
    applied_rich: 2,
    announced: 6,
    announced_rich: 3,
    announced_unrouted: 2,
    images_announced: 3,
    images_with_text: 1,
    images_unrouted: 2,
    images_dropped_too_large: 1,
  })
  assert.equal(verdict?.imageKnown, true)
  assert.equal(verdict?.images, 3)
  assert.equal(verdict?.imagesWithText, 1)
  assert.equal(verdict?.imagesUnrouted, 2)
  assert.equal(verdict?.imagesTooLarge, 1)
  // A picture copy must not inflate the text totals; the two roads differ.
  assert.equal(verdict?.announced, 6)
  assert.equal(verdict?.announcedUnrouted, 2)
})

test('a core without the picture fields hides the row instead of printing 0', () => {
  const older = clipboardVerdict({
    available: true,
    rich_text: true,
    applied: 2,
    announced: 1,
    announced_rich: 0,
    announced_unrouted: 0,
  })
  assert.equal(older?.imageKnown, false)
  assert.equal(older?.images, 0)

  const fresh = clipboardVerdict({
    available: true,
    rich_text: true,
    images_announced: 0,
    images_with_text: 0,
    images_unrouted: 0,
    images_dropped_too_large: 0,
  })
  assert.equal(fresh?.imageKnown, true)
  assert.equal(fresh?.images, 0)
})

test('the home clipboard chip names the backend the host reports', () => {
  assert.deepEqual(
    clipboardChipHint({ available: true, backend: ' x11-selection ' }),
    { kind: 'backend', value: 'x11-selection' },
  )
})

test('a working clipboard host without a backend name leaves the chip plain', () => {
  assert.equal(clipboardChipHint({ available: true }), null)
  assert.equal(clipboardChipHint({ available: true, backend: '  ' }), null)
  // "none" is the host's placeholder for a missing backend, never a name.
  assert.equal(clipboardChipHint({ available: true, backend: 'none' }), null)
})

test('the home clipboard chip explains why sync is off', () => {
  assert.deepEqual(
    clipboardChipHint({
      available: false,
      backend: 'disabled',
      note: ' clipboard sync disabled by configuration ',
    }),
    { kind: 'note', value: 'clipboard sync disabled by configuration' },
  )
  assert.deepEqual(
    clipboardChipHint({
      available: false,
      backend: 'x11-selection',
      note: 'X11 selection bridged through XWayland',
    }),
    { kind: 'note', value: 'X11 selection bridged through XWayland' },
  )
})

test('no clipboard block or no reason leaves the chip without a tooltip', () => {
  assert.equal(clipboardChipHint(undefined), null)
  assert.equal(clipboardChipHint(null), null)
  assert.equal(clipboardChipHint({ available: false }), null)
  assert.equal(clipboardChipHint({ available: false, backend: 'none' }), null)
})
