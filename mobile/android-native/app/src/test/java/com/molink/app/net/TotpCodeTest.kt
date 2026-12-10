package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class TotpCodeTest {
    @Test
    fun keepsSixDigits() {
        assertEquals("123456", TotpCode.normalize("123456"))
    }

    @Test
    fun dropsAuthenticatorSpacing() {
        // What an authenticator app shows and what a paste carries.
        assertEquals("123456", TotpCode.normalize("123 456"))
        assertEquals("123456", TotpCode.normalize(" 123-456 "))
        assertEquals("123456", TotpCode.normalize("123456\n"))
    }

    @Test
    fun truncatesToTheSixDigitsTheHostAccepts() {
        assertEquals("123456", TotpCode.normalize("1234567"))
    }

    @Test
    fun rejectsShortAndEmptyInput() {
        assertEquals("123", TotpCode.normalize("1 2 3"))
        assertFalse(TotpCode.ready("12345"))
        assertFalse(TotpCode.ready(""))
        assertFalse(TotpCode.ready("abc"))
    }

    @Test
    fun readyNeedsSixDigitsAfterNormalizing() {
        assertTrue(TotpCode.ready("123 456"))
        assertTrue(TotpCode.ready("1234567"))
        assertFalse(TotpCode.ready("12345"))
    }
}
