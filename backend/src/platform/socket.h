#ifndef MOLINK_PLATFORM_SOCKET_H
#define MOLINK_PLATFORM_SOCKET_H

// One definition of the socket primitives the host uses outside the transport
// stack: the handle type, Winsock startup, error classification and the few
// options the discovery, port-forward and peer-probe paths share. Before this
// header each of those three files carried its own `socket_t` typedef, its own
// WSAStartup and its own would-block/EINTR mapping, so a fix in one did not
// reach the others.
//
// Only this header may name Winsock or POSIX socket symbols; callers use
// platform:: names and stay free of #ifdef.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <cstddef>

namespace molink::platform {

#if defined(_WIN32)
using socket_handle = SOCKET;
using socket_length = int;
inline constexpr socket_handle invalid_socket = INVALID_SOCKET;
#else
using socket_handle = int;
using socket_length = socklen_t;
inline constexpr socket_handle invalid_socket = -1;
#endif

/// Start the socket subsystem, exactly once per process.
///
/// POSIX has nothing to start and always answers true. Winsock's WSAStartup is
/// reference counted and must precede the first socket call, so every entry
/// point that creates a socket calls this instead of trusting an earlier
/// initialiser to have run.
inline bool socket_system_ready() {
#if defined(_WIN32)
  static const bool ready = [] {
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return ready;
#else
  return true;
#endif
}

/// Error code of the last failed socket call on this thread.
inline int socket_error() {
#if defined(_WIN32)
  return WSAGetLastError();
#else
  return errno;
#endif
}

/// Outcome of a non-blocking connect: 0 when it succeeded, otherwise the
/// connection-level error the stack recorded for this socket.
///
/// Winsock wants an `int` length and a `char*` buffer while POSIX wants
/// `socklen_t` and `void*`; that difference used to live in the port-forward
/// connect loop. A failed query reports 0, which callers treat as "not yet
/// connected" rather than as a connection error.
inline int pending_socket_error(socket_handle fd) {
  int value = 0;
  socket_length length = sizeof(value);
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                   reinterpret_cast<char*>(&value), &length) != 0) {
    return 0;
  }
  return value;
}

/// The call would have blocked and should be retried when the socket is ready.
inline bool error_would_block(int error) {
#if defined(_WIN32)
  return error == WSAEWOULDBLOCK;
#else
  return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

/// A non-blocking connect is still under way (not yet failed).
inline bool error_in_progress(int error) {
#if defined(_WIN32)
  return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
#else
  return error == EINPROGRESS;
#endif
}

/// The call was interrupted by a signal; retrying is the right response.
inline bool error_interrupted(int error) {
#if defined(_WIN32)
  return error == WSAEINTR;
#else
  return error == EINTR;
#endif
}

/// The deadline expired. Winsock reports WSAETIMEDOUT for a receive that ran
/// out its SO_RCVTIMEO; POSIX reports ETIMEDOUT for a blocking connect and
/// EAGAIN for the receive case, which is why `error_read_idle` exists below.
inline bool error_timed_out(int error) {
#if defined(_WIN32)
  return error == WSAETIMEDOUT;
#else
  return error == ETIMEDOUT;
#endif
}

/// A blocking read ended without data, and the right response is to wait
/// again rather than treat it as a failure: the deadline expired, the socket
/// was momentarily empty, or a signal cut the call short. This is the case a
/// beacon loop hits every half second, so it gets one name instead of a
/// three-way `||` chain in each caller.
inline bool error_read_idle(int error) {
  return error_would_block(error) || error_timed_out(error) ||
         error_interrupted(error);
}

inline void close_socket(socket_handle fd) {
#if defined(_WIN32)
  if (fd != invalid_socket) ::closesocket(fd);
#else
  if (fd >= 0) ::close(fd);
#endif
}

/// Stop both directions without closing the descriptor, so a pending reader
/// wakes up before the handle is released.
inline void shutdown_socket(socket_handle fd) {
#if defined(_WIN32)
  if (fd != invalid_socket) ::shutdown(fd, SD_BOTH);
#else
  if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
#endif
}

inline bool set_nonblocking(socket_handle fd, bool enabled) {
#if defined(_WIN32)
  u_long value = enabled ? 1 : 0;
  return ::ioctlsocket(fd, FIONBIO, &value) == 0;
#else
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  const int next = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  return ::fcntl(fd, F_SETFL, next) == 0;
#endif
}

/// Disable Nagle on a stream socket. Best effort: forwarded ports carry
/// interactive traffic where the extra 40 ms delay is felt.
inline void set_nodelay(socket_handle fd) {
  const int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&one), sizeof(one));
}

/// Allow a listener to bind while a previous connection is in TIME_WAIT.
inline void set_reuse_address(socket_handle fd) {
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&one), sizeof(one));
}

/// Deadline for a blocking receive. On Windows the value is a DWORD count of
/// milliseconds; POSIX expects a timeval, which is why the two are built here.
inline void set_receive_timeout(socket_handle fd, int milliseconds) {
#if defined(_WIN32)
  DWORD value = static_cast<DWORD>(milliseconds);
#else
  timeval value{milliseconds / 1000, (milliseconds % 1000) * 1000};
#endif
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&value), sizeof(value));
}

inline void set_send_timeout(socket_handle fd, int milliseconds) {
#if defined(_WIN32)
  DWORD value = static_cast<DWORD>(milliseconds);
#else
  timeval value{milliseconds / 1000, (milliseconds % 1000) * 1000};
#endif
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&value), sizeof(value));
}

// ---------------------------------------------------------------------------
// Readiness
// ---------------------------------------------------------------------------
//
// poll()-based readiness, never select()/FD_SET. FD_SET aborts the process
// once a descriptor reaches FD_SETSIZE (1024 with glibc's _FORTIFY_SOURCE:
// __GI___fdelt_chk -> __GI___fortify_fail -> SIGABRT). A long-running host
// easily holds more than 1024 descriptors - one socket per forwarded port
// connection - so any select() over them is a crash waiting to happen. poll()
// has no such limit; Winsock's equivalent is WSAPoll().

#if defined(_WIN32)
inline constexpr short poll_read = POLLRDNORM;
inline constexpr short poll_write = POLLWRNORM;
#else
inline constexpr short poll_read = POLLIN;
inline constexpr short poll_write = POLLOUT;
#endif

/// Wait up to @p timeout_ms for @p fd to become ready for @p events.
///
/// Returns true when poll reports any actionable event for the descriptor,
/// including POLLERR/POLLHUP/POLLNVAL: a failed non-blocking connect shows up
/// as an error/hangup, and the caller is expected to read SO_ERROR afterwards.
/// Returns false on timeout or an unrecoverable poll error. Interruption by a
/// signal is retried internally so the timeout stays an upper bound.
inline bool wait_socket(socket_handle fd, short events, int timeout_ms) {
  for (;;) {
#if defined(_WIN32)
    WSAPOLLFD pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int ready = ::WSAPoll(&pfd, 1, timeout_ms);
    if (ready > 0) {
      return (pfd.revents & (events | POLLERR | POLLHUP | POLLNVAL)) != 0;
    }
    if (ready == 0) return false;
    if (::WSAGetLastError() == WSAEINTR) continue;
    return false;
#else
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int ready = ::poll(&pfd, 1, timeout_ms);
    if (ready > 0) {
      return (pfd.revents & (events | POLLERR | POLLHUP | POLLNVAL)) != 0;
    }
    if (ready == 0) return false;
    if (errno == EINTR) continue;
    return false;
#endif
  }
}

/// poll() equivalent of select() with only the write set: true when a
/// non-blocking connect has a result to report (success, error or hangup).
inline bool wait_writable(socket_handle fd, int timeout_ms) {
  return wait_socket(fd, poll_write, timeout_ms);
}

/// poll() equivalent of select() with only the read set.
inline bool wait_readable(socket_handle fd, int timeout_ms) {
  return wait_socket(fd, poll_read, timeout_ms);
}

}  // namespace molink::platform

#endif  // MOLINK_PLATFORM_SOCKET_H
