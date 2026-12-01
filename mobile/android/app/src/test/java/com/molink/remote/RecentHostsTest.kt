package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Test

class RecentHostsTest {

    private fun entry(
        host: String,
        port: Int = 28418,
        label: String = "",
        at: Long = 0,
    ) = RecentHost(host, port, label, at)

    @Test
    fun emptyInputStaysEmpty() {
        assertEquals(emptyList<RecentHost>(), RecentHosts.normalize(emptyList()))
    }

    @Test
    fun newestUseComesFirst() {
        val list = RecentHosts.normalize(
            listOf(
                entry("a.lan", at = 10),
                entry("b.lan", at = 30),
                entry("c.lan", at = 20),
            ),
        )
        assertEquals(listOf("b.lan", "c.lan", "a.lan"), list.map { it.address })
    }

    @Test
    fun authoritiesDeduplicateCaseInsensitively() {
        val list = RecentHosts.normalize(
            listOf(
                entry("Host.LAN", label = "old", at = 10),
                entry("host.lan", label = "new", at = 20),
            ),
        )
        assertEquals(1, list.size)
        // The newest row wins, including its spelling and label.
        assertEquals("host.lan", list[0].address)
        assertEquals("new", list[0].label)
        assertEquals(20, list[0].lastUsedAtMillis)
    }

    @Test
    fun theSameHostOnAnotherPortIsAnotherRow() {
        val list = RecentHosts.normalize(
            listOf(entry("host", 28418, at = 1), entry("host", 9000, at = 2)),
        )
        assertEquals(2, list.size)
        assertEquals(listOf("host:9000", "host:28418"), list.map { it.authority })
    }

    @Test
    fun theListIsCappedAtTwelve() {
        val many = (1..20).map { entry("host$it", at = it.toLong()) }
        val list = RecentHosts.normalize(many)
        assertEquals(RecentHosts.LIMIT, list.size)
        assertEquals(12, list.size)
        assertEquals("host20", list.first().address)
        assertEquals("host9", list.last().address)
    }

    @Test
    fun bracketedIpv6EntriesAreStoredBareAndRebracketedForDisplay() {
        val list = RecentHosts.normalize(
            listOf(entry("[fe80::1]", at = 1)),
        )
        assertEquals("fe80::1", list.single().address)
        assertEquals("[fe80::1]:28418", list.single().authority)
    }

    @Test
    fun malformedRowsAreDroppedInsteadOfFailingTheList() {
        val list = RecentHosts.normalize(
            listOf(
                entry("", at = 1),
                entry("   ", at = 2),
                entry("bad-port", port = 0, at = 3),
                entry("bad-port", port = 70000, at = 4),
                entry("good", at = 5),
            ),
        )
        assertEquals(listOf("good"), list.map { it.address })
    }

    @Test
    fun recordingMovesTheTargetToTheFrontAndKeepsTheKnownName() {
        val before = listOf(
            entry("other.lan", label = "Other", at = 50),
            entry("host.lan", label = "Office PC", at = 10),
        )
        val after = RecentHosts.record(before, "host.lan", 28418, "", nowMillis = 60)
        assertEquals(listOf("host.lan", "other.lan"), after.map { it.address })
        assertEquals("Office PC", after[0].label)
        assertEquals(60, after[0].lastUsedAtMillis)
    }

    @Test
    fun recordingCarriesTheNewLabelAndTheCodeIsNotPartOfTheRow() {
        val after = RecentHosts.record(emptyList(), "host.lan", 28418, "Desk", 5)
        assertEquals("Desk", after.single().label)
        assertEquals(
            listOf("address", "port", "label", "lastUsedAtMillis", "deviceId").sorted(),
            RecentHost::class.java.declaredFields
                .filterNot { it.isSynthetic }
                .map { it.name }
                .sorted(),
        )
    }

    @Test
    fun theRawDeviceIdSurvivesALaterNameUpdate() {
        val byId = RecentHosts.record(
            emptyList(),
            address = "203.0.113.7",
            port = 28418,
            label = "",
            nowMillis = 10,
            deviceId = "GHQE8K9SG",
        )
        assertEquals("GHQE8K9SG", byId.single().deviceId)

        // The welcome carries the device name but not the ID; both stay.
        val named = RecentHosts.record(byId, "203.0.113.7", 28418, "Office PC", 20)
        assertEquals("Office PC", named.single().label)
        assertEquals("GHQE8K9SG", named.single().deviceId)
    }

    @Test
    fun removeMatchesCaseInsensitivelyAndIgnoresUnknownValues() {
        val before = listOf(entry("Host.LAN", at = 2), entry("other", at = 1))
        assertEquals(
            listOf("other"),
            RecentHosts.remove(before, "host.lan:28418").map { it.address },
        )
        assertEquals(before.size, RecentHosts.remove(before, "nothing:28418").size)
    }

    @Test
    fun displayNameFallsBackToTheAuthority() {
        assertEquals("Office PC", RecentHosts.displayName(entry("host", label = " Office PC ")))
        assertEquals("[fe80::1]:28418", RecentHosts.displayName(entry("fe80::1")))
    }

    @Test
    fun displayLinePutsTheDeviceNameBeforeTheAddress() {
        assertEquals(
            "Office PC · host:28418",
            RecentHosts.displayLine(entry("host", label = " Office PC ")),
        )
        // Unnamed rows keep only the address, never a dangling separator.
        assertEquals("[fe80::1]:28418", RecentHosts.displayLine(entry("fe80::1")))
    }
}
