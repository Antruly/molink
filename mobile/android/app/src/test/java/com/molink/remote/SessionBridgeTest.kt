package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The contract between lib/shell-session.ts and the Android bridge:
 * `window.MolinkSession.ended(reason)` and `.hostName(name)`.
 */
class SessionBridgeTest {

    @Test
    fun everyWireReasonParses() {
        assertEquals(SessionEndReason.CLOSE, SessionBridge.parseEndReason("close"))
        assertEquals(
            SessionEndReason.UNAUTHORIZED,
            SessionBridge.parseEndReason("unauthorized"),
        )
        assertEquals(SessionEndReason.GAVE_UP, SessionBridge.parseEndReason("gave_up"))
        assertEquals(SessionEndReason.USER, SessionBridge.parseEndReason("user"))
        assertEquals(
            listOf("close", "unauthorized", "gave_up", "user"),
            SessionEndReason.entries.map { it.wire },
        )
    }

    @Test
    fun reasonParsingToleratesCaseAndWhitespace() {
        assertEquals(
            SessionEndReason.UNAUTHORIZED,
            SessionBridge.parseEndReason("  Unauthorized "),
        )
        assertEquals(SessionEndReason.GAVE_UP, SessionBridge.parseEndReason("GAVE_UP"))
    }

    @Test
    fun anUnknownOrMissingReasonDegradesToClose() {
        // The page only calls ended on a terminal path, so the session is over
        // even when a newer page names the reason differently.
        for (raw in listOf(null, "", "   ", "disconnected", "retry", "user_closed")) {
            assertEquals(raw, SessionEndReason.CLOSE, SessionBridge.parseEndReason(raw))
        }
    }

    @Test
    fun hostNamesAreTrimmedAndBlankMeansNoName() {
        assertEquals("Office PC", SessionBridge.cleanHostName("  Office PC  "))
        assertEquals("工作电脑", SessionBridge.cleanHostName("工作电脑"))
        assertEquals("", SessionBridge.cleanHostName(null))
        assertEquals("", SessionBridge.cleanHostName("   "))
        assertEquals(
            SessionBridge.MAX_HOST_NAME,
            SessionBridge.cleanHostName("x".repeat(SessionBridge.MAX_HOST_NAME + 40)).length,
        )
    }

    @Test
    fun theBridgeForwardsTheParsedEvents() {
        val events = mutableListOf<String>()
        val bridge = MolinkSessionBridge(
            trusted = { true },
            onEnded = { events.add("ended:${it.wire}") },
            onHostName = { events.add("name:$it") },
        )
        bridge.ended("GAVE_UP ")
        bridge.hostName("  Desk  ")
        // A blank name must not reach the store: it would erase a known label.
        bridge.hostName("   ")
        bridge.hostName(null)
        assertEquals(listOf("ended:gave_up", "name:Desk"), events)
    }

    @Test
    fun anUntrustedPageCannotStopTheServiceOrRenameAHost() {
        val events = mutableListOf<String>()
        val bridge = MolinkSessionBridge(
            trusted = { false },
            onEnded = { events.add("ended:${it.wire}") },
            onHostName = { events.add("name:$it") },
        )
        bridge.ended("close")
        bridge.hostName("Desk")
        assertEquals(emptyList<String>(), events)
    }

    @Test
    fun anEmptyLabelKeepsTheKnownDeviceName() {
        val before = listOf(
            RecentHost("host.lan", 28418, "Office PC", 10),
            RecentHost("other.lan", 28418, "", 20),
        )
        // The welcome did not carry a name this time (older host / reconnect).
        val after = RecentHosts.record(before, "host.lan", 28418, "", 30)
        assertEquals("Office PC", after.first().label)
        assertEquals(30, after.first().lastUsedAtMillis)

        val named = RecentHosts.record(after, "host.lan", 28418, "Desk", 40)
        assertEquals("Desk", named.first().label)
        assertEquals("Desk · host.lan:28418", RecentHosts.displayLine(named.first()))
    }
}
