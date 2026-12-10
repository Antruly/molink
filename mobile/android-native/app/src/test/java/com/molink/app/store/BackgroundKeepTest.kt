package com.molink.app.store

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class BackgroundKeepTest {

    @Test
    fun `an exempt app reads as whitelisted`() {
        assertEquals("已加入白名单", BackgroundKeep.stateLabel(true))
        assertEquals("查看", BackgroundKeep.buttonLabel(true))
        assertTrue(BackgroundKeep.description(true).contains("更不容易被断开"))
    }

    @Test
    fun `a restricted app explains the consequence and the fix`() {
        assertEquals("省电策略可能限制后台连接", BackgroundKeep.stateLabel(false))
        assertEquals("去设置", BackgroundKeep.buttonLabel(false))
        val text = BackgroundKeep.description(false)
        assertTrue(text.contains("掉线"))
        assertTrue(text.contains("白名单"))
    }

    @Test
    fun `the two states never read the same`() {
        assertNotEquals(BackgroundKeep.stateLabel(true), BackgroundKeep.stateLabel(false))
        assertNotEquals(BackgroundKeep.description(true), BackgroundKeep.description(false))
    }

    @Test
    fun `the home card needs both a live session and a restriction`() {
        assertTrue(BackgroundKeep.showHomeCard(exempt = false, liveSessions = 1))
        assertTrue(BackgroundKeep.showHomeCard(exempt = false, liveSessions = 4))
        assertFalse(BackgroundKeep.showHomeCard(exempt = true, liveSessions = 2))
        assertFalse(BackgroundKeep.showHomeCard(exempt = false, liveSessions = 0))
    }
}
