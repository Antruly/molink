package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.HostSession
import org.junit.Assert.assertEquals
import org.junit.Test

class SessionGroupsTest {

    private fun connected() = ConnectionState.Connected(hostSession())

    private fun hostSession() = HostSession(
        session = "s",
        protocol = 1,
        service = "molink",
        version = "0.12.75",
        screenWidth = 640,
        screenHeight = 360,
        tileWidth = 64,
        tileHeight = 36,
        tileCodec = "bgra",
        captureBackend = "synthetic",
        synthetic = true,
        videoMode = "tiles",
        streamCodecs = emptyList(),
        pushSupported = false,
    )

    @Test
    fun `a live socket is connected, a dead one is offline`() {
        assertEquals(SessionBucket.LIVE, SessionGroups.bucketOf(connected()))
        assertEquals(
            SessionBucket.DIALING,
            SessionGroups.bucketOf(ConnectionState.Connecting("正在连接")),
        )
        assertEquals(
            SessionBucket.DIALING,
            SessionGroups.bucketOf(ConnectionState.Reconnecting(2, "network")),
        )
        assertEquals(
            SessionBucket.OFFLINE,
            SessionGroups.bucketOf(ConnectionState.Failed("连不上")),
        )
        assertEquals(SessionBucket.OFFLINE, SessionGroups.bucketOf(ConnectionState.Idle))
        assertEquals(SessionBucket.OFFLINE, SessionGroups.bucketOf(null))
    }

    @Test
    fun `sections come live, then dialing, then offline`() {
        val items = listOf(
            "dead" to ConnectionState.Failed("连不上") as ConnectionState?,
            "dial" to ConnectionState.Connecting("正在连接"),
            "live" to connected(),
        )
        val sections = SessionGroups.group(items)
        assertEquals(
            listOf(SessionBucket.LIVE, SessionBucket.DIALING, SessionBucket.OFFLINE),
            sections.map { it.first },
        )
        assertEquals(listOf("live"), sections[0].second.map { it.first })
        assertEquals(listOf("dial"), sections[1].second.map { it.first })
        assertEquals(listOf("dead"), sections[2].second.map { it.first })
    }

    @Test
    fun `an empty bucket is dropped and order inside a bucket is kept`() {
        val items = listOf(
            "b" to connected() as ConnectionState?,
            "a" to connected(),
            "c" to ConnectionState.Idle,
        )
        val sections = SessionGroups.group(items)
        assertEquals(2, sections.size)
        assertEquals(listOf("b", "a"), sections[0].second.map { it.first })
        assertEquals(listOf("c"), sections[1].second.map { it.first })
    }

    @Test
    fun `one bucket is still one section`() {
        val sections = SessionGroups.group(
            listOf("only" to connected() as ConnectionState?),
        )
        assertEquals(1, sections.size)
        assertEquals(SessionBucket.LIVE, sections[0].first)
    }

    @Test
    fun `no sessions means no sections`() {
        val none = emptyList<Pair<String, ConnectionState?>>()
        assertEquals(emptyList<SessionBucket>(), SessionGroups.group(none).map { it.first })
    }
}
