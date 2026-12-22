import test from 'node:test'
import assert from 'node:assert/strict'

import { mergeRequestRects, mergeTileCells, planTilePack } from './tile-refresh.ts'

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

test('a nearly full 3x3 block merges into its bounding box', () => {
  const clean = new Set(['0,0', '2,2'])
  const result = mergeTileCells(3, 3, 128, (col, row) =>
    !clean.has(`${col},${row}`),
  )
  assert.equal(result.cells, 7)
  assert.equal(result.rects.length, 1)
  assert.deepEqual(result.rects[0], { x: 0, y: 0, w: 3 * 128, h: 3 * 128 })
})

test('planTilePack covers every stale cell once and never costs more than single cells', () => {
  let seed = 20261222
  const rand = () => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff
    return seed / 0x7fffffff
  }
  for (let round = 0; round < 30; round += 1) {
    const cols = 4 + (round % 5)
    const rows = 3 + (round % 4)
    const stale = new Set()
    for (let row = 0; row < rows; row += 1) {
      for (let col = 0; col < cols; col += 1) {
        if (rand() < 0.35) stale.add(`${col},${row}`)
      }
    }
    const rects = planTilePack(cols, rows, (c, r) => stale.has(`${c},${r}`))
    const seen = new Map()
    let cost = 0
    for (const rect of rects) {
      assert.equal(rect.x % 128, 0)
      assert.equal(rect.y % 128, 0)
      const c0 = rect.x / 128
      const r0 = rect.y / 128
      const c1 = c0 + rect.w / 128 - 1
      const r1 = r0 + rect.h / 128 - 1
      cost += 1 + ((rect.w / 128) * (rect.h / 128))
      for (let r = r0; r <= r1; r += 1) {
        for (let c = c0; c <= c1; c += 1) {
          const key = `${c},${r}`
          seen.set(key, (seen.get(key) || 0) + 1)
        }
      }
    }
    for (const key of stale) assert.equal(seen.get(key), 1)
    for (const [, hits] of seen) assert.equal(hits, 1)
    assert.ok(cost <= stale.size * 2 + 1e-9)
  }
})
