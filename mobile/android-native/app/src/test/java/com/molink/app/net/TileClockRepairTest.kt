package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class TileClockRepairTest {

    private fun board(cols: Int, rows: Int, block: (Int, Int) -> Boolean): List<TileRect> =
        TileClockRepair.planTilePack(cols, rows) { col, row -> block(col, row) }

    @Test
    fun `a nearly full 3x3 block merges into one rectangle`() {
        val clean = setOf(0 to 0, 2 to 2)
        val rects = board(3, 3) { col, row -> (col to row) !in clean }
        assertEquals(1, rects.size)
        assertEquals(TileRect(0, 0, 3 * 128, 3 * 128), rects[0])
    }

    @Test
    fun `no stale cells asks for nothing`() {
        assertTrue(board(15, 9) { _, _ -> false }.isEmpty())
        assertTrue(board(0, 0) { _, _ -> true }.isEmpty())
    }

    @Test
    fun `one second of clock skew is tolerated, one microsecond more is stale`() {
        val applied = 1_000_000L
        assertFalse(TileClockRepair.isStale(applied + 1_000_000L, applied))
        assertTrue(TileClockRepair.isStale(applied + 1_000_001L, applied))
        // A cell never painted has the web client's zero baseline.
        assertFalse(TileClockRepair.isStale(1_000_000L, null))
        assertTrue(TileClockRepair.isStale(1_000_001L, null))
    }

    @Test
    fun `a cell covered only at the boundary is marked applied`() {
        val applied = HashMap<Long, Long>()
        // Tile starting exactly on cell 1 covers cell 1 only.
        TileClockRepair.noteApplied(applied, x = 128, y = 0, w = 128, h = 128, tsUs = 500)
        assertEquals(setOf(TileClockRepair.cellKey(1, 0)), applied.keys)
        // A tile straddling the 128 px boundary touches both cells.
        applied.clear()
        TileClockRepair.noteApplied(applied, x = 120, y = 0, w = 16, h = 1, tsUs = 700)
        assertEquals(
            setOf(TileClockRepair.cellKey(0, 0), TileClockRepair.cellKey(1, 0)),
            applied.keys,
        )
        // A stamp never moves backwards.
        TileClockRepair.noteApplied(applied, x = 120, y = 0, w = 16, h = 1, tsUs = 300)
        assertEquals(700L, applied[TileClockRepair.cellKey(0, 0)])
    }

    @Test
    fun `tile clock payload parses and names only the stale cells`() {
        val cols = 3
        val rows = 2
        val stamp = 50_000_000L
        val buffer = ByteBuffer.allocate(8 + cols * rows * 8).order(ByteOrder.LITTLE_ENDIAN)
        buffer.putShort(cols.toShort())
        buffer.putShort(rows.toShort())
        buffer.putShort(128)
        buffer.putShort(0)
        // Cell (1,0) and (2,1) are newer than what this client applied.
        for (row in 0 until rows) {
            for (col in 0 until cols) {
                val stale = (col == 1 && row == 0) || (col == 2 && row == 1)
                val ts = if (stale) stamp else stamp - 5_000_000L
                buffer.putLong(ts)
            }
        }
        val clock = TileClockRepair.parse(buffer.array())
        assertNotNull(clock)
        val applied = HashMap<Long, Long>()
        // Everything was applied at the old stamp.
        for (row in 0 until rows) {
            for (col in 0 until cols) {
                applied[TileClockRepair.cellKey(col, row)] = stamp - 5_000_000L
            }
        }
        val rects = TileClockRepair.staleRects(clock!!, applied)
        assertEquals(2, rects.size)
        assertEquals(TileRect(128, 0, 128, 128), rects[0])
        assertEquals(TileRect(256, 128, 128, 128), rects[1])
        // A malformed payload is refused instead of painting garbage.
        assertNull(TileClockRepair.parse(ByteArray(7)))
        val wrongCell = buffer.array().copyOf()
        wrongCell[4] = 64
        assertNull(TileClockRepair.parse(wrongCell))
        assertNull(TileClockRepair.parse(buffer.array().copyOf(buffer.array().size - 1)))
    }

    @Test
    fun `every stale cell is covered once, without overlap, at no more than single-cell cost`() {
        var seed = 20261222L
        fun rand(): Double {
            seed = (seed * 1103515245L + 12345L) and 0x7fffffffL
            return seed.toDouble() / 0x7fffffffL.toDouble()
        }
        for (round in 0 until 30) {
            val cols = 4 + (round % 5)
            val rows = 3 + (round % 4)
            val stale = HashSet<Pair<Int, Int>>()
            for (row in 0 until rows) {
                for (col in 0 until cols) {
                    if (rand() < 0.35) stale.add(col to row)
                }
            }
            val rects = board(cols, rows) { col, row -> (col to row) in stale }
            val seen = HashMap<Pair<Int, Int>, Int>()
            var cost = 0f
            for (rect in rects) {
                assertEquals(0, rect.x % 128)
                assertEquals(0, rect.y % 128)
                assertTrue(rect.w > 0 && rect.h > 0)
                val c0 = rect.x / 128
                val r0 = rect.y / 128
                val c1 = c0 + rect.w / 128 - 1
                val r1 = r0 + rect.h / 128 - 1
                assertTrue(c0 >= 0 && c1 < cols && r0 >= 0 && r1 < rows)
                cost += 1f + (rect.w / 128) * (rect.h / 128)
                for (r in r0..r1) {
                    for (c in c0..c1) {
                        val key = c to r
                        seen[key] = (seen[key] ?: 0) + 1
                    }
                }
            }
            for (key in stale) assertEquals(1, seen[key])
            for ((_, hits) in seen) assertEquals(1, hits)
            assertTrue(cost <= stale.size * 2f + 1e-4f)
        }
    }
}
