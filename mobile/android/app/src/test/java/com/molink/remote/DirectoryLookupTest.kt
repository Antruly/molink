package com.molink.remote

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.InputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread

/**
 * The directory lookup is exercised against a real socket server rather than
 * MockWebServer, which is not part of this module's offline dependency set.
 * It covers the four answers the setup screen has to tell apart: a hit, an
 * offline ID (404), rate limiting (429), and a silent server (timeout, which
 * must be retried once).
 */
class DirectoryLookupTest {

    @Test
    fun theDefaultDirectoryIncludesItsPort() {
        // The directory listens on 28430, not 443. A URL without the port
        // makes every lookup talk to a closed port, which the app reports as
        // a timeout - the symptom that looked like "ID connection is broken".
        assertTrue(
            DirectoryLookup.DEFAULT_DIRECTORY.contains(":28430"),
        )
    }

    private val servers = mutableListOf<ServerSocket>()
    private val requests = AtomicInteger(0)

    @After
    fun tearDown() {
        for (server in servers) {
            runCatching { server.close() }
        }
    }

    private fun start(handler: (Socket) -> Unit): String {
        val server = ServerSocket(0, 50, InetAddress.getByName("127.0.0.1"))
        servers.add(server)
        thread(isDaemon = true, name = "directory-test-server") {
            while (!server.isClosed) {
                val socket = try {
                    server.accept()
                } catch (_: Exception) {
                    break
                }
                requests.incrementAndGet()
                // One worker per connection: a silent handler must not stop the
                // accept loop from seeing the retry.
                thread(isDaemon = true) { socket.use(handler) }
            }
        }
        return "http://127.0.0.1:${server.localPort}"
    }

    private fun respond(socket: Socket, status: String, body: String) {
        readRequest(socket.getInputStream())
        val bytes = body.toByteArray(Charsets.UTF_8)
        val head = "HTTP/1.1 $status\r\n" +
            "Content-Type: application/json\r\n" +
            "Content-Length: ${bytes.size}\r\n" +
            "Connection: close\r\n\r\n"
        socket.getOutputStream().apply {
            write(head.toByteArray(Charsets.US_ASCII))
            write(bytes)
            flush()
        }
    }

    private fun readRequest(input: InputStream) {
        val reader = input.bufferedReader()
        while (true) {
            val line = reader.readLine() ?: return
            if (line.isEmpty()) return
        }
    }

    private fun waitForRequests(count: Int) {
        val deadline = System.currentTimeMillis() + 2_000
        while (requests.get() < count && System.currentTimeMillis() < deadline) {
            Thread.sleep(10)
        }
    }

    @Test
    fun a200ResponseYieldsTheHostAndPort() {
        val url = start { socket ->
            respond(
                socket,
                "200 OK",
                """{"id":"GHQE8K9SG","online":true,"host":"203.0.113.7",""" +
                    """"port":28418,"version":"0.12.49"}""",
            )
        }
        val lookup = DirectoryLookup(url, readTimeoutMillis = 1_000)
        val result = lookup.lookup("GHQE8K9SG")

        assertEquals(DirectoryLookup.Result.Found("203.0.113.7", 28418), result)
        assertEquals(1, requests.get())
    }

    @Test
    fun a404MeansTheDeviceIsOfflineAndIsNotRetried() {
        val url = start { socket ->
            respond(socket, "404 Not Found", """{"code":"device_offline"}""")
        }
        val lookup = DirectoryLookup(url, readTimeoutMillis = 1_000)
        val result = lookup.lookup("GHQE8K9SG")

        assertEquals(DirectoryLookup.Result.Offline, result)
        assertEquals(R.string.directory_offline, lookup.messageRes(result))
        assertEquals(1, requests.get())
    }

    @Test
    fun a429MeansTheLookupWasRateLimitedAndIsNotRetried() {
        val url = start { socket ->
            respond(socket, "429 Too Many Requests", """{"code":"rate_limited"}""")
        }
        val lookup = DirectoryLookup(url, readTimeoutMillis = 1_000)
        val result = lookup.lookup("GHQE8K9SG")

        assertEquals(DirectoryLookup.Result.RateLimited, result)
        assertEquals(R.string.directory_rate_limited, lookup.messageRes(result))
        assertEquals(1, requests.get())
    }

    @Test
    fun aTimeoutFailsWithTheNetworkMessageAfterOneRetry() {
        // Accept, read nothing, answer nothing: the client hits its read
        // timeout on both attempts.
        val url = start { _ -> Thread.sleep(2_000) }
        val lookup = DirectoryLookup(
            url,
            connectTimeoutMillis = 500,
            readTimeoutMillis = 150,
            retryDelayMillis = 20,
        )
        val result = lookup.lookup("GHQE8K9SG")

        assertTrue(result is DirectoryLookup.Result.Failed)
        assertEquals("timeout", (result as DirectoryLookup.Result.Failed).detail)
        assertEquals(R.string.directory_unavailable, lookup.messageRes(result))
        waitForRequests(2)
        assertEquals(2, requests.get())
    }

    @Test
    fun aConnectionRefusedIsReportedAsTheDirectoryError() {
        // Bind and immediately close: the port is (almost certainly) free, so
        // both attempts fail to connect.
        val closed = ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))
        val port = closed.localPort
        closed.close()
        val lookup = DirectoryLookup(
            "http://127.0.0.1:$port",
            connectTimeoutMillis = 1_000,
            readTimeoutMillis = 1_000,
            retryDelayMillis = 10,
        )
        val result = lookup.lookup("GHQE8K9SG")

        assertTrue(result is DirectoryLookup.Result.Failed)
        assertEquals(R.string.directory_unavailable, lookup.messageRes(result))
    }

    @Test
    fun aResolvedAddressIsCachedForSixtySeconds() {
        val url = start { socket ->
            respond(
                socket,
                "200 OK",
                """{"id":"GHQE8K9SG","online":true,"host":"203.0.113.7","port":28418}""",
            )
        }
        var now = 0L
        val lookup = DirectoryLookup(url, readTimeoutMillis = 1_000, clock = { now })

        assertEquals(
            DirectoryLookup.Result.Found("203.0.113.7", 28418),
            lookup.lookup("GHQE8K9SG"),
        )
        // A second press reuses the cache instead of asking again.
        assertEquals(
            DirectoryLookup.Result.Found("203.0.113.7", 28418),
            lookup.lookup("GHQE8K9SG"),
        )
        assertEquals(1, requests.get())

        now = 60_000
        assertEquals(
            DirectoryLookup.Result.Found("203.0.113.7", 28418),
            lookup.lookup("GHQE8K9SG"),
        )
        waitForRequests(2)
        assertEquals(2, requests.get())
    }
}
