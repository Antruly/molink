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

interface Run {
  c0: number
  c1: number
  r0: number
  r1: number
}

function mergeMask(
  cols: number,
  rows: number,
  cell: number,
  stale: (col: number, row: number) => boolean,
): MergedCells {
  if (cols <= 0 || rows <= 0 || cell <= 0) return { rects: [], cells: 0 }
  let cells = 0
  const runs: Run[] = []
  let active: Run[] = []
  const emit = (run: Run) => {
    runs.push(run)
  }
  for (let row = 0; row <= rows; row += 1) {
    const rowRuns: Array<[number, number]> = []
    if (row < rows) {
      for (let col = 0; col < cols; ) {
        if (!stale(col, row)) {
          col += 1
          continue
        }
        const start = col
        cells += 1
        col += 1
        while (col < cols && stale(col, row)) {
          cells += 1
          col += 1
        }
        rowRuns.push([start, col - 1])
      }
    }
    const next: Run[] = []
    for (const previous of active) {
      const match = rowRuns.find(
        ([c0, c1]) => c0 === previous.c0 && c1 === previous.c1,
      )
      if (match !== undefined) {
        next.push({ ...previous, r1: row })
      } else {
        emit(previous)
      }
    }
    for (const [c0, c1] of rowRuns) {
      if (next.some((run) => run.c0 === c0 && run.c1 === c1)) continue
      if (active.some((run) => run.c0 === c0 && run.c1 === c1)) continue
      next.push({ c0, c1, r0: row, r1: row })
    }
    active = next
  }
  const rects = runs
    .map((run) => ({
      x: run.c0 * cell,
      y: run.r0 * cell,
      w: (run.c1 - run.c0 + 1) * cell,
      h: (run.r1 - run.r0 + 1) * cell,
    }))
    .sort((left, right) => left.y - right.y || left.x - right.x)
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
