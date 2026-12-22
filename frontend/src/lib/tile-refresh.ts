// Tile-clock repair: turn the set of stale 128 px cells into merged screen
// rectangles. Adjacent cells are combined first into horizontal runs, then
// runs with the same column span are stacked vertically. A whole-screen loss
// therefore travels as one rectangle instead of 135 tiny patches.
export interface TileRect {
  x: number
  y: number
  w: number
  h: number
}

export interface MergedCells {
  rects: TileRect[]
  cells: number
}

// Optimal merged rectangles: guillotine partition DP over all sub-rectangles.
// Cost model: every blob pays a fixed pack overhead (blobCost), every covered
// cell pays its pixels (cellCost) because a merged box also re-sends cells
// inside the box that did not go stale. With the default 1:1 weights an
// adjacent pair or a nearly full block merges, while a box that would drag
// in extra cells only breaks even or loses and stays split.
export function planTilePack(
  cols: number,
  rows: number,
  isStale: (col: number, row: number) => boolean,
  blobCost = 1,
  cellCost = 1,
): TileRect[] {
  if (cols <= 0 || rows <= 0) return []
  const dirty = new Uint8Array(cols * rows)
  for (let row = 0; row < rows; row += 1) {
    for (let col = 0; col < cols; col += 1) {
      if (isStale(col, row)) dirty[row * cols + col] = 1
    }
  }
  // 2-D prefix sums of stale cells.
  const stride = cols + 1
  const pref = new Int32Array((rows + 1) * stride)
  for (let row = 0; row < rows; row += 1) {
    for (let col = 0; col < cols; col += 1) {
      pref[(row + 1) * stride + col + 1] =
        dirty[row * cols + col] +
        pref[row * stride + col + 1] +
        pref[(row + 1) * stride + col] -
        pref[row * stride + col]
    }
  }
  const countIn = (r0: number, r1: number, c0: number, c1: number) =>
    pref[(r1 + 1) * stride + c1 + 1] -
    pref[r0 * stride + c1 + 1] -
    pref[(r1 + 1) * stride + c0] +
    pref[r0 * stride + c0]

  const idx4 = (r0: number, r1: number, c0: number, c1: number) =>
    ((r0 * rows + r1) * cols + c0) * cols + c1
  const total = rows * rows * cols * cols
  const dp = new Float64Array(total).fill(Infinity)
  const split = new Int16Array(total)
  for (let h = 1; h <= rows; h += 1) {
    for (let w = 1; w <= cols; w += 1) {
      for (let r0 = 0; r0 + h <= rows; r0 += 1) {
        const r1 = r0 + h - 1
        for (let c0 = 0; c0 + w <= cols; c0 += 1) {
          const c1 = c0 + w - 1
          const at = idx4(r0, r1, c0, c1)
          if (countIn(r0, r1, c0, c1) === 0) {
            dp[at] = 0
            continue
          }
          let best = blobCost + cellCost * h * w
          let choice = 0
          for (let k = 1; k < h; k += 1) {
            const cand =
              dp[idx4(r0, r0 + k - 1, c0, c1)] + dp[idx4(r0 + k, r1, c0, c1)]
            if (cand < best) {
              best = cand
              choice = k
            }
          }
          for (let k = 1; k < w; k += 1) {
            const cand =
              dp[idx4(r0, r1, c0, c0 + k - 1)] + dp[idx4(r0, r1, c0 + k, c1)]
            if (cand < best) {
              best = cand
              choice = -k
            }
          }
          dp[at] = best
          split[at] = choice
        }
      }
    }
  }
  const rects: TileRect[] = []
  const stack: Array<[number, number, number, number]> = [[0, rows - 1, 0, cols - 1]]
  while (stack.length > 0) {
    const [r0, r1, c0, c1] = stack.pop() as [number, number, number, number]
    if (countIn(r0, r1, c0, c1) === 0) continue
    const code = split[idx4(r0, r1, c0, c1)]
    if (code === 0) {
      rects.push({
        x: c0 * 128,
        y: r0 * 128,
        w: (c1 - c0 + 1) * 128,
        h: (r1 - r0 + 1) * 128,
      })
    } else if (code > 0) {
      stack.push([r0 + code, r1, c0, c1])
      stack.push([r0, r0 + code - 1, c0, c1])
    } else {
      const k = -code
      stack.push([r0, r1, c0 + k, c1])
      stack.push([r0, r1, c0, c0 + k - 1])
    }
  }
  return rects
}

function mergeMask(
  cols: number,
  rows: number,
  cell: number,
  stale: (col: number, row: number) => boolean,
): MergedCells {
  if (cols <= 0 || rows <= 0 || cell <= 0) return { rects: [], cells: 0 }
  let cells = 0
  for (let row = 0; row < rows; row += 1) {
    for (let col = 0; col < cols; col += 1) {
      if (stale(col, row)) cells += 1
    }
  }
  if (cells === 0) return { rects: [], cells: 0 }
  const grid = planTilePack(cols, rows, stale)
  const rects = cell === 128
    ? grid
    : grid.map((rect) => ({
        x: (rect.x / 128) * cell,
        y: (rect.y / 128) * cell,
        w: (rect.w / 128) * cell,
        h: (rect.h / 128) * cell,
      }))
  return { rects, cells }
}

export function mergeTileCells(
  cols: number,
  rows: number,
  cell: number,
  isStale: (col: number, row: number) => boolean,
): MergedCells {
  return mergeMask(cols, rows, cell, isStale)
}

/// Merge arbitrary request rectangles (e.g. from dropped-frame repairs) by
/// marking the 128 px cells they cover and applying the same shape rule.
export function mergeRequestRects(rects: TileRect[], cell = 128): TileRect[] {
  if (rects.length === 0) return []
  let maxX = 0
  let maxY = 0
  for (const rect of rects) {
    maxX = Math.max(maxX, rect.x + Math.max(0, rect.w))
    maxY = Math.max(maxY, rect.y + Math.max(0, rect.h))
  }
  const cols = Math.ceil(maxX / cell)
  const rows = Math.ceil(maxY / cell)
  if (cols <= 0 || rows <= 0) return []
  const covered = new Set<string>()
  for (const rect of rects) {
    if (rect.w <= 0 || rect.h <= 0) continue
    const firstX = Math.floor(rect.x / cell)
    const firstY = Math.floor(rect.y / cell)
    const lastX = Math.floor((rect.x + rect.w - 1) / cell)
    const lastY = Math.floor((rect.y + rect.h - 1) / cell)
    for (let row = firstY; row <= lastY; row += 1) {
      for (let col = firstX; col <= lastX; col += 1) {
        if (col >= 0 && row >= 0) covered.add(`${col},${row}`)
      }
    }
  }
  return mergeMask(cols, rows, cell, (col, row) =>
    covered.has(`${col},${row}`),
  ).rects
}
