import test from 'node:test'
import assert from 'node:assert/strict'

import { mergeRequestRects, mergeTileCells } from './tile-refresh.ts'

test('no stale cells asks for nothing', () => {
  const result = mergeTileCells(15, 9, 128, () => false)
  assert.equal(result.cells, 0)
  assert.deepEqual(result.rects, [])
})

test('a full 1080p grid merges to one full-screen rectangle', () => {
  const result = mergeTileCells(15, 9, 128, () => true)
  assert.equal(result.cells, 135)
  assert.equal(result.rects.length, 1)
  assert.deepEqual(result.rects[0], { x: 0, y: 0, w: 15 * 128, h: 9 * 128 })
})

test('adjacent rows and columns merge vertically', () => {
  const stale = new Set(['2,3', '3,3', '2,4', '3,4', '6,1'])
  const result = mergeTileCells(10, 8, 128, (col, row) =>
    stale.has(`${col},${row}`),
  )
  assert.equal(result.cells, 5)
  assert.equal(result.rects.length, 2)
  assert.deepEqual(result.rects[0], { x: 6 * 128, y: 128, w: 128, h: 128 })
  assert.deepEqual(result.rects[1], { x: 2 * 128, y: 3 * 128, w: 256, h: 256 })
})

test('scattered cells never exceed the cell count and stay aligned', () => {
  const stale = new Set(['0,0', '2,0', '4,0', '6,0', '8,0', '0,2', '2,2', '4,2', '6,2', '8,2'])
  const result = mergeTileCells(10, 4, 128, (col, row) =>
    stale.has(`${col},${row}`),
  )
  assert.equal(result.cells, 10)
  assert.equal(result.rects.length, 10)
  for (const rect of result.rects) {
    assert.equal(rect.x % 128, 0)
    assert.equal(rect.y % 128, 0)
    assert.ok(rect.w > 0 && rect.h > 0)
  }
})

test('drop repairs merge their rectangles on the same grid', () => {
  const merged = mergeRequestRects([
    { x: 0, y: 0, w: 256, h: 128 },
    { x: 256, y: 0, w: 128, h: 128 },
    { x: 128, y: 128, w: 128, h: 128 },
  ])
  assert.equal(merged.length, 2)
  assert.deepEqual(merged[0], { x: 0, y: 0, w: 384, h: 128 })
  assert.deepEqual(merged[1], { x: 128, y: 128, w: 128, h: 128 })
})
