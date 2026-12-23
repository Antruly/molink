package com.molink.app.net

import java.nio.ByteBuffer
import java.nio.ByteOrder

/// One rectangle of screen pixels, in the coordinates a `request-tiles` JSON
/// message uses.
data class TileRect(val x: Int, val y: Int, val w: Int, val h: Int)

/// The host's per-cell freshness map (`tile_clock`, 0x15): every 128 px screen
/// cell with the capture timestamp (epoch microseconds) of its newest pixels.
data class TileClock(
    val cols: Int,
    val rows: Int,
    val cell: Int,
    val stampsUs: LongArray,
)

/// Pure tile-clock repair: parse the host's per-cell stamp map, compare it
/// with what this client has applied, and merge the stale cells into the
/// cheapest set of screen rectangles. A lost refresh therefore repairs itself
/// on the next clock tick instead of leaving a stale rectangle on screen.
///
/// The merge is the same guillotine-partition DP as
/// `frontend/src/lib/tile-refresh.ts` (`planTilePack`): every blob pays a
/// fixed pack overhead, every covered cell pays its pixels, so adjacent cells
/// merge while a box that would drag in extra clean cells stays split.
object TileClockRepair {

    /// The wire cell size the protocol fixes for `tile_clock`.
    const val CELL = 128

    /// A cell counts as stale only when the host's stamp is more than this far
    /// ahead of what was applied, so ordinary delivery jitter never triggers a
    /// repair.
    const val STALE_WINDOW_US = 1_000_000L

    /// At most one `request-tiles` per second from the clock; the host sends
    /// one clock per second, and a repair that is already in flight must not
    /// trigger a second request.
    const val CLOCK_REQUEST_GAP_MS = 1_000L

    /// Map key for a cell: row in the upper 32 bits, column in the lower 32.
    fun cellKey(col: Int, row: Int): Long = (row.toLong() shl 32) or (col.toLong() and 0xffffffffL)

    /// Parses a `tile_clock` payload: u16 cols, u16 rows, u16 cell, u16
    /// reserved, then `cols * rows` little-endian u64 capture timestamps.
    /// Returns null for a malformed or unexpected-size payload.
    fun parse(payload: ByteArray): TileClock? {
        if (payload.size < 8) return null
        val view = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val cols = view.getShort(0).toInt() and 0xffff
        val rows = view.getShort(2).toInt() and 0xffff
        val cell = view.getShort(4).toInt() and 0xffff
        if (cols == 0 || rows == 0 || cell != CELL) return null
        val count = cols * rows
        if (payload.size < 8 + count * 8) return null
        val stamps = LongArray(count)
        for (i in 0 until count) stamps[i] = view.getLong(8 + i * 8)
        return TileClock(cols = cols, rows = rows, cell = cell, stampsUs = stamps)
    }

    /// A cell is stale when the host's newest pixels are more than the one
    /// second window newer than what this client last applied there. A cell
    /// with no applied stamp at all has the baseline 0, matching the web
    /// client: once the host has a picture, an unpainted cell is stale.
    fun isStale(hostTsUs: Long, appliedTsUs: Long?): Boolean =
        hostTsUs > (appliedTsUs ?: 0L) + STALE_WINDOW_US

    /// The pixel rectangles covering every stale cell, merged optimally.
    /// Returns an empty list for a static screen with no stale cell.
    fun staleRects(clock: TileClock, appliedAt: Map<Long, Long>): List<TileRect> =
        planTilePack(clock.cols, clock.rows, cell = clock.cell) { col, row ->
            isStale(clock.stampsUs[row * clock.cols + col], appliedAt[cellKey(col, row)])
        }

    /// Records that a frame carrying `tsUs` painted the screen rectangle
    /// (`x`, `y`, `w`, `h`) in pixels. Every 128 px cell the rectangle touches
    /// is marked, including a cell only partially covered; a stamp never goes
    /// backwards.
    fun noteApplied(
        appliedAt: MutableMap<Long, Long>,
        x: Int,
        y: Int,
        w: Int,
        h: Int,
        tsUs: Long,
        cell: Int = CELL,
    ) {
        if (w <= 0 || h <= 0) return
        val firstX = Math.floorDiv(x, cell)
        val firstY = Math.floorDiv(y, cell)
        val lastX = Math.floorDiv(x + w - 1, cell)
        val lastY = Math.floorDiv(y + h - 1, cell)
        for (row in firstY..lastY) {
            for (col in firstX..lastX) {
                val key = cellKey(col, row)
                val previous = appliedAt[key]
                if (previous == null || tsUs > previous) appliedAt[key] = tsUs
            }
        }
    }

    /// Optimal merged rectangles over all sub-rectangles (guillotine partition
    /// DP). Cost model: every blob pays `blobCost`, every covered cell pays
    /// `cellCost` because a merged box also re-sends cells inside it that did
    /// not go stale.
    fun planTilePack(
        cols: Int,
        rows: Int,
        blobCost: Float = 1f,
        cellCost: Float = 1f,
        cell: Int = CELL,
        isStale: (col: Int, row: Int) -> Boolean,
    ): List<TileRect> {
        if (cols <= 0 || rows <= 0) return emptyList()
        val dirty = ByteArray(cols * rows)
        for (row in 0 until rows) {
            for (col in 0 until cols) {
                if (isStale(col, row)) dirty[row * cols + col] = 1
            }
        }
        // 2-D prefix sums of stale cells.
        val stride = cols + 1
        val pref = IntArray((rows + 1) * stride)
        for (row in 0 until rows) {
            for (col in 0 until cols) {
                pref[(row + 1) * stride + col + 1] =
                    dirty[row * cols + col].toInt() +
                    pref[row * stride + col + 1] +
                    pref[(row + 1) * stride + col] -
                    pref[row * stride + col]
            }
        }
        fun countIn(r0: Int, r1: Int, c0: Int, c1: Int): Int =
            pref[(r1 + 1) * stride + c1 + 1] -
                pref[r0 * stride + c1 + 1] -
                pref[(r1 + 1) * stride + c0] +
                pref[r0 * stride + c0]

        fun idx4(r0: Int, r1: Int, c0: Int, c1: Int): Int =
            ((r0 * rows + r1) * cols + c0) * cols + c1

        val total = rows * rows * cols * cols
        val dp = FloatArray(total) { Float.POSITIVE_INFINITY }
        val split = ShortArray(total)
        for (h in 1..rows) {
            for (w in 1..cols) {
                for (r0 in 0..rows - h) {
                    val r1 = r0 + h - 1
                    for (c0 in 0..cols - w) {
                        val c1 = c0 + w - 1
                        val at = idx4(r0, r1, c0, c1)
                        if (countIn(r0, r1, c0, c1) == 0) {
                            dp[at] = 0f
                            continue
                        }
                        var best = blobCost + cellCost * (h * w)
                        var choice = 0
                        for (k in 1 until h) {
                            val cand =
                                dp[idx4(r0, r0 + k - 1, c0, c1)] +
                                    dp[idx4(r0 + k, r1, c0, c1)]
                            if (cand < best) {
                                best = cand
                                choice = k
                            }
                        }
                        for (k in 1 until w) {
                            val cand =
                                dp[idx4(r0, r1, c0, c0 + k - 1)] +
                                    dp[idx4(r0, r1, c0 + k, c1)]
                            if (cand < best) {
                                best = cand
                                choice = -k
                            }
                        }
                        dp[at] = best
                        split[at] = choice.toShort()
                    }
                }
            }
        }
        val rects = ArrayList<TileRect>()
        // Rectangles are emitted in a deterministic order; a list of
        // IntArray(r0, r1, c0, c1) used as a stack avoids boxed allocations
        // on the socket thread.
        val stack = ArrayList<IntArray>()
        stack.add(intArrayOf(0, rows - 1, 0, cols - 1))
        while (stack.isNotEmpty()) {
            val item = stack.removeAt(stack.size - 1)
            val r0 = item[0]
            val r1 = item[1]
            val c0 = item[2]
            val c1 = item[3]
            if (countIn(r0, r1, c0, c1) == 0) continue
            val code = split[idx4(r0, r1, c0, c1)].toInt()
            if (code == 0) {
                rects.add(
                    TileRect(
                        x = c0 * cell,
                        y = r0 * cell,
                        w = (c1 - c0 + 1) * cell,
                        h = (r1 - r0 + 1) * cell,
                    ),
                )
            } else if (code > 0) {
                stack.add(intArrayOf(r0 + code, r1, c0, c1))
                stack.add(intArrayOf(r0, r0 + code - 1, c0, c1))
            } else {
                val k = -code
                stack.add(intArrayOf(r0, r1, c0 + k, c1))
                stack.add(intArrayOf(r0, r1, c0, c0 + k - 1))
            }
        }
        return rects
    }
}
