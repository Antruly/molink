package com.molink.app.store

import org.junit.Assert.assertEquals
import org.junit.Test

/// The recent list is the home page's only navigation surface, so its order
/// must be stable and explainable: pinned hosts first, then newest first, and
/// the address as the final tiebreak so two entries with the same timestamp
/// never swap places between recompositions.
class RecentHostsOrderTest {
    private fun host(address: String, used: Long, favorite: Boolean = false) =
        RecentHost(address = address, label = address, lastUsed = used, favorite = favorite)

    @Test
    fun pinnedHostComesFirstEvenWhenItIsOlder() {
        val ordered = orderRecentHosts(
            listOf(
                host("10.0.0.2:40701", used = 300),
                host("10.0.0.1:40701", used = 100, favorite = true),
                host("10.0.0.3:40701", used = 200),
            ),
        )
        assertEquals(
            listOf("10.0.0.1:40701", "10.0.0.2:40701", "10.0.0.3:40701"),
            ordered.map { it.address },
        )
    }

    @Test
    fun recentsStayNewestFirst() {
        val ordered = orderRecentHosts(
            listOf(
                host("a:40701", used = 100),
                host("b:40701", used = 300),
                host("c:40701", used = 200),
            ),
        )
        assertEquals(listOf("b:40701", "c:40701", "a:40701"), ordered.map { it.address })
    }

    @Test
    fun sameTimestampFallsBackToAddress() {
        val ordered = orderRecentHosts(
            listOf(host("b:40701", used = 50), host("a:40701", used = 50)),
        )
        assertEquals(listOf("a:40701", "b:40701"), ordered.map { it.address })
    }

    @Test
    fun duplicateAddressKeepsTheFirstEntry() {
        val ordered = orderRecentHosts(
            listOf(
                host("a:40701", used = 100),
                host("a:40701", used = 900),
            ),
        )
        assertEquals(1, ordered.size)
        assertEquals(100L, ordered.first().lastUsed)
    }
}
