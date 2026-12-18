// The platform socket layer, exercised on a real loopback connection: the
// handle type, error classification and option setters must behave the same
// on Winsock and POSIX, because the discovery, port-forward and peer-probe
// paths all rely on them.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "platform/socket.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq(long long actual, long long wanted, const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got %lld, wanted %lld)\n", description,
               actual, wanted);
}

struct socket_pair {
  platform::socket_handle listener = platform::invalid_socket;
  platform::socket_handle client = platform::invalid_socket;
  platform::socket_handle server = platform::invalid_socket;

  ~socket_pair() {
    platform::close_socket(client);
    platform::close_socket(server);
    platform::close_socket(listener);
  }
};

/// Listener + connected client/server over 127.0.0.1 on an OS-chosen port.
bool connect_loopback(socket_pair& pair) {
  pair.listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (pair.listener == platform::invalid_socket) return false;
  platform::set_reuse_address(pair.listener);

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  if (::bind(pair.listener, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0) {
    return false;
  }
  if (::listen(pair.listener, 1) != 0) return false;

  platform::socket_length length = sizeof(address);
  if (::getsockname(pair.listener, reinterpret_cast<sockaddr*>(&address),
                    &length) != 0) {
    return false;
  }

  pair.client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (pair.client == platform::invalid_socket) return false;
  if (::connect(pair.client, reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) != 0) {
    return false;
  }
  pair.server = ::accept(pair.listener, nullptr, nullptr);
  return pair.server != platform::invalid_socket;
}

void test_option_settings() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "loopback listener and connection come up");
    return;
  }
  expect(true, "loopback listener and connection come up");

  platform::set_nodelay(pair.client);
  int nodelay = 0;
  platform::socket_length nodelay_length = sizeof(nodelay);
  const int nodelay_status =
      ::getsockopt(pair.client, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<char*>(&nodelay), &nodelay_length);
  expect(nodelay_status == 0, "TCP_NODELAY can be read back");
  expect_eq(nodelay, 1, "set_nodelay enables TCP_NODELAY");

  platform::set_reuse_address(pair.listener);
  int reuse = 0;
  platform::socket_length reuse_length = sizeof(reuse);
  const int reuse_status =
      ::getsockopt(pair.listener, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<char*>(&reuse), &reuse_length);
  expect(reuse_status == 0, "SO_REUSEADDR can be read back");
  expect_eq(reuse, 1, "set_reuse_address enables SO_REUSEADDR");
}

void test_nonblocking_round_trip() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "non-blocking round trip has a connection");
    return;
  }

  expect(platform::set_nonblocking(pair.client, true),
         "set_nonblocking accepts enable");
  char buffer[8] = {};
  const int empty_read =
      static_cast<int>(::recv(pair.client, buffer, sizeof(buffer), 0));
  expect(empty_read == -1, "an idle non-blocking recv reports no data");
  expect(platform::error_would_block(platform::socket_error()),
         "an idle non-blocking recv maps to would-block");

  expect(platform::set_nonblocking(pair.client, false),
         "set_nonblocking accepts disable");
  const char payload = 'x';
  const int sent = static_cast<int>(::send(pair.server, &payload, 1, 0));
  expect_eq(sent, 1, "the peer accepts one byte");
  const int received = static_cast<int>(::recv(pair.client, buffer, 1, 0));
  expect_eq(received, 1, "a blocking recv returns the byte");
  expect_eq(buffer[0], 'x', "the byte survives the round trip");
}

void test_pending_socket_error() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "pending-error test has a connection");
    return;
  }
  expect_eq(platform::pending_socket_error(pair.client), 0,
            "a connected socket reports no pending error");

  // Bind a listener on an OS-chosen port, release it, then start a
  // non-blocking connect to that now-unused port. The stack records
  // ECONNREFUSED in SO_ERROR, which is exactly what the port-forward connect
  // loop reads to decide the attempt failed and the next address should be
  // tried.
  platform::socket_handle listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == platform::invalid_socket) {
    expect(false, "the refused-connect probe gets a listener");
    return;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  platform::socket_length address_length = sizeof(address);
  if (::bind(listener, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                    &address_length) != 0) {
    platform::close_socket(listener);
    expect(false, "the refused-connect probe learns its port");
    return;
  }
  platform::close_socket(listener);

  platform::socket_handle refused = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (refused == platform::invalid_socket) {
    expect(false, "the refused connect gets a socket");
    return;
  }
  platform::set_nonblocking(refused, true);
  ::connect(refused, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  bool writable = false;
  for (int attempt = 0; attempt < 200 && !writable; ++attempt) {
    writable = platform::wait_writable(refused, 10);
  }
  expect(writable, "the refused connect becomes writable");
  expect(platform::pending_socket_error(refused) != 0,
         "a refused connect leaves an error on the socket");
  platform::close_socket(refused);
}

void test_timeout_and_shutdown() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "timeout test has a connection");
    return;
  }

  platform::set_receive_timeout(pair.client, 120);
  char buffer[8] = {};
  const int timed_out =
      static_cast<int>(::recv(pair.client, buffer, sizeof(buffer), 0));
  expect_eq(timed_out, -1, "a receive timeout returns -1");
  const int error = platform::socket_error();
  // Winsock reports WSAETIMEDOUT, POSIX reports EAGAIN: both are the idle case
  // the beacon loop keeps running through.
  expect(platform::error_read_idle(error),
         "the timeout maps to the idle read predicate");
  expect(!platform::error_interrupted(error),
         "a timeout is not an interrupted call");

  platform::shutdown_socket(pair.client);
  const int after_shutdown =
      static_cast<int>(::recv(pair.server, buffer, sizeof(buffer), 0));
  expect_eq(after_shutdown, 0, "shutdown delivers end-of-stream");
}

void test_error_mapping() {
  expect(platform::error_would_block(0) == false,
         "success is not treated as would-block");
  expect(platform::error_in_progress(0) == false,
         "success is not treated as in-progress");
  expect(platform::error_interrupted(0) == false,
         "success is not treated as interrupted");
  expect(platform::error_timed_out(0) == false,
         "success is not treated as a timeout");
  expect(platform::error_read_idle(0) == false,
         "success is not an idle read");

#if defined(_WIN32)
  expect(platform::error_would_block(WSAEWOULDBLOCK),
         "WSAEWOULDBLOCK is would-block");
  expect(platform::error_in_progress(WSAEINPROGRESS),
         "WSAEINPROGRESS is in-progress");
  expect(platform::error_interrupted(WSAEINTR), "WSAEINTR is interrupted");
  expect(platform::error_timed_out(WSAETIMEDOUT),
         "WSAETIMEDOUT is a timeout");
  expect(platform::error_read_idle(WSAETIMEDOUT),
         "WSAETIMEDOUT is an idle read");
  expect(!platform::error_read_idle(WSAECONNRESET),
         "WSAECONNRESET is a real error, not an idle read");
#else
  expect(platform::error_would_block(EAGAIN), "EAGAIN is would-block");
  expect(platform::error_in_progress(EINPROGRESS),
         "EINPROGRESS is in-progress");
  expect(platform::error_interrupted(EINTR), "EINTR is interrupted");
  expect(platform::error_timed_out(ETIMEDOUT), "ETIMEDOUT is a timeout");
  expect(platform::error_read_idle(EAGAIN) && platform::error_read_idle(EINTR),
         "would-block and interrupted both count as an idle read");
  expect(!platform::error_read_idle(ECONNRESET),
         "ECONNRESET is a real error, not an idle read");
#endif

  expect(!platform::error_would_block(-1), "an unknown error is not would-block");
}

void test_invalid_handle_is_harmless() {
  platform::close_socket(platform::invalid_socket);
  platform::shutdown_socket(platform::invalid_socket);
  expect(true, "closing and shutting the invalid handle is a no-op");
  expect(platform::socket_system_ready(), "the socket subsystem is ready");
}

}  // namespace

void test_readiness() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "readiness test has a connection");
    return;
  }

  // Nothing has been sent, so a read poll must run out its timeout rather than
  // report readiness early. This is the branch the port-forward accept loop
  // relies on to stay cheap between connections.
  const auto started = std::chrono::steady_clock::now();
  const bool idle_readable = platform::wait_readable(pair.client, 60);
  const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  expect(!idle_readable, "an idle connection is not readable");
  expect(waited >= 50, "wait_readable honours the timeout");
  expect(waited < 2000, "wait_readable returns once the timeout expires");

  // A writable socket with room in the send buffer reports ready at once.
  expect(platform::wait_writable(pair.client, 200),
         "a connected socket is writable");

  // Data sitting in the receive queue is an actionable read event.
  const char payload = 'r';
  expect_eq(::send(pair.server, &payload, 1, 0), 1,
            "the peer accepts one readiness byte");
  expect(platform::wait_readable(pair.client, 500),
         "pending data appears as readable");

  // A peer close shows up as a read event too; the caller reads EOF next.
  platform::close_socket(pair.server);
  pair.server = platform::invalid_socket;
  expect(platform::wait_readable(pair.client, 500),
         "a closed peer appears as readable");
  char drained[4] = {};
  expect_eq(::recv(pair.client, drained, sizeof(drained), 0), 1,
            "the buffered byte is still readable");
  expect_eq(::recv(pair.client, drained, sizeof(drained), 0), 0,
            "the next read reports EOF");
}

// A slow peer leaves bytes in the kernel's send buffer after the library's
// own write queue has emptied. Reading them back must lower the figure, or
// the websocket window built on it would never reopen.
void test_send_queue_bytes() {
  socket_pair pair;
  if (!connect_loopback(pair)) {
    expect(false, "send-queue test has a connection");
    return;
  }
  expect_eq(static_cast<long long>(
                platform::socket_send_queue_bytes(pair.server)),
            0, "a fresh connection has nothing queued in the kernel");

  platform::set_nonblocking(pair.server, true);
  platform::set_nonblocking(pair.client, true);
  std::string block(256 * 1024, 'q');
  std::size_t sent = 0;
  while (sent < block.size()) {
    const auto wrote =
        ::send(pair.server, block.data() + sent, block.size() - sent, 0);
    if (wrote <= 0) break;
    sent += static_cast<std::size_t>(wrote);
  }
  const std::size_t queued = platform::socket_send_queue_bytes(pair.server);
  if (platform::socket_send_queue_supported()) {
    expect(sent > 0, "the kernel accepted bytes for an unread peer");
    expect(queued > 0, "unread bytes show up in the kernel send queue");
  } else {
    expect_eq(static_cast<long long>(queued), 0,
              "an unsupported platform reports no kernel send queue");
  }

  std::string buffer(64 * 1024, '\0');
  for (;;) {
    const auto got = ::recv(pair.client, buffer.data(), buffer.size(), 0);
    if (got <= 0) break;
  }
  if (platform::socket_send_queue_supported()) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::size_t after = queued;
    while (std::chrono::steady_clock::now() < deadline) {
      after = platform::socket_send_queue_bytes(pair.server);
      if (after == 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    expect_eq(static_cast<long long>(after), 0,
              "reading the peer drains the kernel send queue");
  }
}

// A relay endpoint given as a name may resolve to both families while the
// directory is reachable over IPv4 only. The helper keeps the first attempt on
// the family the directory was reached over, and must leave literals alone --
// an IPv6 literal that got rewritten to an A record would be a bug of its own.
void test_prefer_ipv4_literal() {
  expect(molink::platform::prefer_ipv4_literal("") == "",
         "an empty host stays empty");
  expect(molink::platform::prefer_ipv4_literal("127.0.0.1") == "127.0.0.1",
         "an IPv4 literal is returned unchanged");
  expect(molink::platform::prefer_ipv4_literal("::1") == "::1",
         "an IPv6 literal is returned unchanged");
  expect(molink::platform::prefer_ipv4_literal("[::1]") == "[::1]",
         "a bracketed IPv6 literal is returned unchanged");
  expect(molink::platform::prefer_ipv4_literal("localhost") == "127.0.0.1",
         "a name with an A record resolves to its IPv4 literal");
  const std::string missing = "no-such-host.invalid";
  expect(molink::platform::prefer_ipv4_literal(missing) == missing,
         "a name without an A record is returned unchanged");
}

int main() {
  test_error_mapping();
  test_invalid_handle_is_harmless();
  test_option_settings();
  test_nonblocking_round_trip();
  test_pending_socket_error();
  test_timeout_and_shutdown();
  test_readiness();
  test_send_queue_bytes();
  test_prefer_ipv4_literal();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
