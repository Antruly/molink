package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.io.IOException
import java.net.ConnectException
import java.net.UnknownHostException
import javax.net.ssl.SSLException
import javax.net.ssl.SSLHandshakeException

class ConnectDiagnosisTest {

    @Test
    fun webClientDisabledNamesTheBrowserClientSwitch() {
        val result = ConnectDiagnosis.diagnose(
            403,
            """{"type":"error","code":"web_client_disabled","message":"remote web access is disabled"}""",
            null,
        )
        assertEquals(R.string.web_client_disabled, result?.messageRes)
        assertEquals(403, result?.statusCode)
        assertEquals(ConnectDiagnosis.CODE_WEB_CLIENT_DISABLED, result?.code)
    }

    @Test
    fun refusedConnectionIsExplainedAsAConnectionProblem() {
        val result = ConnectDiagnosis.diagnose(
            0,
            null,
            ConnectException("Connection refused"),
        )
        assertEquals(R.string.web_connect_failed, result?.messageRes)
    }

    @Test
    fun unknownHostIsAlsoAConnectionProblem() {
        val result = ConnectDiagnosis.diagnose(0, null, UnknownHostException("bad host"))
        assertEquals(R.string.web_connect_failed, result?.messageRes)
    }

    @Test
    fun wrappedConnectionFailureIsStillClassified() {
        val wrapped = IOException("probe failed", ConnectException("Connection refused"))
        assertEquals(
            R.string.web_connect_failed,
            ConnectDiagnosis.diagnose(0, null, wrapped)?.messageRes,
        )
    }

    @Test
    fun sslHandshakeIsExplainedAsLanEncryption() {
        assertEquals(
            R.string.web_https_required,
            ConnectDiagnosis.diagnose(
                0,
                null,
                SSLHandshakeException("handshake failed"),
            )?.messageRes,
        )
        // The base class covers subclasses other than the handshake one.
        assertEquals(
            R.string.web_https_required,
            ConnectDiagnosis.diagnose(0, null, SSLException("ssl"))?.messageRes,
        )
    }

    @Test
    fun otherHttpErrorsKeepTheStatusAndTheCode() {
        val forbidden = ConnectDiagnosis.diagnose(403, """{"code":"ip_not_allowed"}""", null)
        assertEquals(R.string.web_http_error_code, forbidden?.messageRes)
        assertEquals(listOf<Any>(403, "ip_not_allowed"), forbidden?.args)

        val server = ConnectDiagnosis.diagnose(500, "", null)
        assertEquals(R.string.web_http_error, server?.messageRes)
        assertEquals(listOf<Any>(500), server?.args)
    }

    @Test
    fun anUnknownCodeIsShownVerbatim() {
        // "未知 code" must not be swallowed: show HTTP status + raw code.
        val result = ConnectDiagnosis.diagnose(403, """{"code":"something_new"}""", null)
        assertEquals(R.string.web_http_error_code, result?.messageRes)
        assertEquals("something_new", result?.code)
        assertEquals(listOf<Any>(403, "something_new"), result?.args)
    }

    @Test
    fun anUnparseableBodyFallsBackToTheStatus() {
        val html = ConnectDiagnosis.diagnose(401, "<html>not json</html>", null)
        assertEquals(R.string.web_http_error, html?.messageRes)
        assertEquals(listOf<Any>(401), html?.args)

        val empty = ConnectDiagnosis.diagnose(403, null, null)
        assertEquals(R.string.web_http_error, empty?.messageRes)
        assertEquals(listOf<Any>(403), empty?.args)
    }

    @Test
    fun successIsNotAFailure() {
        assertNull(ConnectDiagnosis.diagnose(200, """{"code":"web_client_disabled"}""", null))
        assertNull(ConnectDiagnosis.diagnose(0, null, null))
    }

    @Test
    fun codeParserAcceptsWhitespaceAndEscapes() {
        assertEquals(
            "web_client_disabled",
            ConnectDiagnosis.parseCode("""{ "code" : "web_client_disabled" }"""),
        )
        assertEquals(
            "a\"b",
            ConnectDiagnosis.parseCode("""{"code":"a\"b"}"""),
        )
        assertEquals(
            "second",
            ConnectDiagnosis.parseCode("""{"message":"code: no","code":"second"}"""),
        )
        assertNull(ConnectDiagnosis.parseCode("""{"message":"no code"}"""))
        assertNull(ConnectDiagnosis.parseCode("""{"code":123}"""))
        assertNull(ConnectDiagnosis.parseCode("""{"code":"unterminated"""))
        assertNull(ConnectDiagnosis.parseCode(null))
    }
}
