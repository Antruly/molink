import test from 'node:test'
import assert from 'node:assert/strict'

import { displayChipInfo } from './display-stats.ts'

test('displayChipInfo reports monitor count and captured size', () => {
  assert.deepEqual(
    displayChipInfo({ count: 2, width: 1920, height: 1080, current: 0 }),
    { count: 2, width: 1920, height: 1080 },
  )
})

test('displayChipInfo accepts numeric strings from older cores', () => {
  assert.deepEqual(
    displayChipInfo({ count: '1', width: '2560', height: '1440' }),
    { count: 1, width: 2560, height: 1440 },
  )
})

test('displayChipInfo hides unusable or absent blocks', () => {
  assert.equal(displayChipInfo(undefined), null)
  assert.equal(displayChipInfo(null), null)
  assert.equal(displayChipInfo({}), null)
  assert.equal(displayChipInfo({ count: 0, width: 1920, height: 1080 }), null)
  assert.equal(displayChipInfo({ count: 1, width: 0, height: 1080 }), null)
  assert.equal(displayChipInfo({ count: 1, width: 1920, height: 0 }), null)
  assert.equal(displayChipInfo({ count: 1, width: -1, height: 1080 }), null)
})
