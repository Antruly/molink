package com.molink.app.net

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class HostRefusalTest {
    @Test
    fun recognisesTheLanSwitchRefusal() {
        // What fetchDevice now builds from the host's JSON body.
        assertTrue(HostRefusal.isAccessDisabled("device http 403 remote_access_disabled"))
        assertTrue(HostRefusal.isAccessDisabled("remote_access_disabled"))
    }

    @Test
    fun recognisesAConnectionClosedWithoutAnAnswer() {
        // The access hook drops a non-local connection before HTTP parsing.
        assertTrue(HostRefusal.isClosedByHost("unexpected end of stream on http://192.168.2.112:40793/..."))
        assertTrue(HostRefusal.isClosedByHost("java.net.SocketException: Connection reset"))
        assertTrue(HostRefusal.isClosedByHost("broken pipe"))
    }

    @Test
    fun aMissingCodeIsNotTheLanSwitch() {
        // /api/device on a LAN address without a bearer answers 401 unauthorized.
        assertFalse(HostRefusal.isAccessDisabled("device http 401 unauthorized"))
        // Loopback Host-header refusal and plain transport failures stay retry/code cases.
        assertFalse(HostRefusal.isAccessDisabled("device http 403 loopback_only"))
        assertFalse(HostRefusal.isAccessDisabled("timeout"))
        assertFalse(HostRefusal.isAccessDisabled("unexpected end of stream"))
        assertFalse(HostRefusal.isAccessDisabled(""))
    }

    @Test
    fun transportTimeoutsAreNotAClosedDoor() {
        // A host that never answered (firewall, sleeping) is a retry case, not
        // a policy refusal: its switch may be perfectly open.
        assertFalse(HostRefusal.isClosedByHost("timeout"))
        assertFalse(HostRefusal.isClosedByHost("Failed to connect to /192.168.2.112:40793"))
        assertFalse(HostRefusal.isClosedByHost("device http 401 unauthorized"))
        assertFalse(HostRefusal.isClosedByHost(""))
    }

    @Test
    fun everyMessageNamesTheSwitchTheUserMustToggle() {
        val switch = "允许局域网/IP 访问"
        assertTrue(HostRefusal.accessDisabledCopy().contains(switch))
        assertTrue(HostRefusal.refusedCopy().contains(switch))
        assertTrue(HostRefusal.unreachableCopy().contains(switch))
        // The unreachable copy also keeps the offline checks, so it reads as
        // advice rather than as a single guess.
        assertTrue(HostRefusal.unreachableCopy().contains("主机在线"))
        assertTrue(HostRefusal.refusedCopy() != HostRefusal.accessDisabledCopy())
    }
}
