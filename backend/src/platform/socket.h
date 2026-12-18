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
#if defined(__linux__)
#include <linux/sockios.h>
#include <sys/ioctl.h>
#endif
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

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

/// Whether socket_send_queue_bytes() reports the kernel's send queue here.
///
/// Linux (SIOCOUTQ) and macOS (SO_NWRITE) expose it; Winsock has no cheap
/// equivalent, so Windows reports 0 and callers keep their own window only.
inline constexpr bool socket_send_queue_supported() {
#if defined(_WIN32)
  return false;
#else
  return true;
#endif
}

/// Bytes a connected TCP socket still holds for the peer: written by the
/// application, not yet acknowledged. The websocket transport's own queue
/// drops a frame the moment its write completes, so on a slow link the bytes
/// pile up in the kernel's socket buffer unseen. Counting them lets the write
/// window bound what the viewer has actually yet to receive instead of only
/// what the library has not handed to the kernel.
///
/// Best effort: returns 0 when the query is unavailable or the socket is gone.
inline std::size_t socket_send_queue_bytes(socket_handle fd) {
#if defined(_WIN32)
  (void)fd;
  return 0;
#elif defined(__APPLE__)
  int queued = 0;
  socklen_t length = sizeof(queued);
  if (::getsockopt(fd, SOL_SOCKET, SO_NWRITE,
                   reinterpret_cast<char*>(&queued), &length) != 0 ||
      queued <= 0) {
    return 0;
  }
  return static_cast<std::size_t>(queued);
#elif defined(__linux__)
  int queued = 0;
  if (::ioctl(fd, SIOCOUTQ, &queued) != 0 || queued <= 0) return 0;
  return static_cast<std::size_t>(queued);
#else
  (void)fd;
  return 0;
#endif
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

// ---------------------------------------------------------------------------
// Dual-stack UDP
// ---------------------------------------------------------------------------
//
// One UDP socket that both families can reach is what a peer-to-peer path
// needs: the host advertises `192.168.1.7:p` and `240e:...:p` on the *same*
// port, so a peer on the LAN uses v4 and a peer on a native IPv6 link uses v6
// without a second listener or a second hole. Windows defaults to v6-only, so
// the flag has to be cleared explicitly before bind; on Linux the default is
// already dual-stack but relying on a sysctl is not a contract.

struct dual_stack_udp {
  socket_handle fd = invalid_socket;
  std::uint16_t port = 0;
  /// True when @p fd is AF_INET6 and accepts IPv4 peers as `::ffff:a.b.c.d`.
  bool ipv6 = false;
};

/// Open a UDP socket bound to @p port (0 = ephemeral) on every interface.
///
/// Prefers an IPv6 socket with IPV6_V6ONLY=0. When the OS has no usable
/// IPv6 (socket() fails or bind on `::` fails), falls back to an IPv4 socket
/// and reports `ipv6 = false`, so a host without v6 keeps working exactly as
/// before. The caller owns the descriptor and closes it with close_socket().
inline dual_stack_udp bind_udp_dual_stack(std::uint16_t port) {
  dual_stack_udp out;
  if (!socket_system_ready()) return out;

  auto make = [](int family) -> socket_handle {
#if defined(_WIN32)
    // libuv's uv_udp_open() needs an overlapped socket on Windows; a plain
    // socket() handle fails the first WSARecv.
    return ::WSASocketW(family, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0,
                        WSA_FLAG_OVERLAPPED);
#else
    return ::socket(family, SOCK_DGRAM, 0);
#endif
  };

  auto bind_any = [port](socket_handle fd, int family) -> std::uint16_t {
    if (family == AF_INET6) {
      sockaddr_in6 address{};
      address.sin6_family = AF_INET6;
      address.sin6_addr = in6addr_any;
      address.sin6_port = htons(port);
      if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
                 sizeof(address)) != 0) {
        return 0;
      }
    } else {
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_ANY);
      address.sin_port = htons(port);
      if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
                 sizeof(address)) != 0) {
        return 0;
      }
    }
    sockaddr_storage bound{};
    socket_length length = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &length) != 0) {
      return 0;
    }
    if (bound.ss_family == AF_INET6) {
      return ntohs(reinterpret_cast<const sockaddr_in6*>(&bound)->sin6_port);
    }
    if (bound.ss_family == AF_INET) {
      return ntohs(reinterpret_cast<const sockaddr_in*>(&bound)->sin_port);
    }
    return 0;
  };

  socket_handle fd = make(AF_INET6);
  if (fd != invalid_socket) {
    const int off = 0;  // accept IPv4 peers on the same descriptor
    const bool flag_ok =
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY,
                     reinterpret_cast<const char*>(&off), sizeof(off)) == 0;
    const std::uint16_t bound = flag_ok ? bind_any(fd, AF_INET6) : 0;
    if (bound != 0) {
      out.fd = fd;
      out.port = bound;
      out.ipv6 = true;
      return out;
    }
    close_socket(fd);
  }

  fd = make(AF_INET);
  if (fd == invalid_socket) return out;
  const std::uint16_t bound = bind_any(fd, AF_INET);
  if (bound == 0) {
    close_socket(fd);
    return out;
  }
  out.fd = fd;
  out.port = bound;
  return out;
}

/// Rewrite an IPv4 destination as its IPv4-mapped IPv6 form, which is how a
/// dual-stack (AF_INET6) socket reaches a `192.0.2.1`-style peer. Returns
/// false when @p dst is already IPv6 or the destination is not IPv4.
inline bool map_v4_to_v6(const struct sockaddr* dst, sockaddr_storage& out,
                         socket_length& out_length) {
  if (dst == nullptr || dst->sa_family != AF_INET) return false;
  const auto* v4 = reinterpret_cast<const sockaddr_in*>(dst);
  sockaddr_in6 mapped{};
  mapped.sin6_family = AF_INET6;
  mapped.sin6_port = v4->sin_port;
  mapped.sin6_addr.s6_addr[10] = 0xff;
  mapped.sin6_addr.s6_addr[11] = 0xff;
  std::memcpy(&mapped.sin6_addr.s6_addr[12], &v4->sin_addr, 4);
  std::memcpy(&out, &mapped, sizeof(mapped));
  out_length = sizeof(mapped);
  return true;
}

/// Rewrite @p address in place when it is an IPv4-mapped IPv6 literal
/// (`::ffff:192.0.2.1` → `192.0.2.1`). libjuice reports the peer of a
/// dual-stack socket in the mapped form; every consumer above this layer
/// (UI, allowlist, dialer) wants the plain IPv4 text it saw before.
/// Returns true when the text was rewritten.
inline bool unmap_v4_mapped(std::string& address) {
  in6_addr parsed{};
  if (::inet_pton(AF_INET6, address.c_str(), &parsed) != 1) return false;
  if (!IN6_IS_ADDR_V4MAPPED(&parsed)) return false;
  in_addr v4{};
  std::memcpy(&v4, &parsed.s6_addr[12], 4);
  char text[INET_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET, &v4, text, sizeof(text)) == nullptr) return false;
  address = text;
  return true;
}

/// Resolve @p host to an IPv4 literal when it has one.
///
/// A relay endpoint whose host is a name may resolve to both families, and the
/// ladder gives each endpoint exactly one try; a directory that is IPv4-only
/// but whose name also carries an AAAA record then fails every attempt on an
/// address the server never bound. Preferring the IPv4 literal keeps the first
/// attempt on the family the directory itself was reached over. Literals (IPv4
/// as well as IPv6, with or without brackets) are returned unchanged, and so is
/// a name without an A record.
inline std::string prefer_ipv4_literal(const std::string& host) {
  if (host.empty()) return host;
  if (host.front() == '[' || host.find(':') != std::string::npos) return host;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* result = nullptr;
  if (::getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 ||
      result == nullptr) {
    return host;
  }
  std::string out = host;
  if (result->ai_addr != nullptr) {
    char text[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET,
                    &reinterpret_cast<const sockaddr_in*>(result->ai_addr)
                         ->sin_addr,
                    text, sizeof(text)) != nullptr) {
      out = text;
    }
  }
  ::freeaddrinfo(result);
  return out;
}

/// True when @p address is an IPv6 literal a peer can dial: not loopback,
/// unspecified, link-local or IPv4-mapped.
inline bool ipv6_is_dialable(const std::string& address) {
  in6_addr parsed{};
  if (::inet_pton(AF_INET6, address.c_str(), &parsed) != 1) return false;
  const auto* bytes = reinterpret_cast<const unsigned char*>(&parsed);
  if (IN6_IS_ADDR_LOOPBACK(&parsed) || IN6_IS_ADDR_UNSPECIFIED(&parsed) ||
      IN6_IS_ADDR_LINKLOCAL(&parsed) || IN6_IS_ADDR_V4MAPPED(&parsed)) {
    return false;
  }
  return !(bytes[0] == 0xff);  // multicast
}

}  // namespace molink::platform

#endif  // MOLINK_PLATFORM_SOCKET_H
