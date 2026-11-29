// Regression test for issue #163.
//
// A heartbeat retrying against an unreachable directory used to leak one uv
// loop per attempt: libuv's asynchronous getaddrinfo cannot be cancelled, so
// `~uvcpp_http_client` had to leave its loop (and that loop's epoll and signal
// pipe descriptors) behind whenever the lookup was still in flight. After a
// few hours at a 30 s retry interval the descriptor table was exhausted,
// `uv_loop_init` failed halfway, libuvcpp ignored the error, and the next
// `uv_run` dereferenced the NULL `internal_fields` of the half-built loop.
//
// The shipped request path now resolves the host itself (with a bounded
// lookup) and connects to a literal address, so a timeout leaves no
// un-cancellable request behind. This test hangs a sentinel hostname in the
// resolver, lowers RLIMIT_NOFILE to 64, hammers the request path with the same
// failure mix the heartbeat sees, and requires 20000 rounds without a crash or
// a growing descriptor table.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "net/directory_http.h"

#if defined(__linux__)

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr int kRounds = 20000;
constexpr int kRoundTimeoutMs = 25;

// ---------------------------------------------------------------------------
// A resolver that never answers for the sentinel hostname
// ---------------------------------------------------------------------------

/// Interposed on the executable's symbol table: libuv and the bounded resolver
/// both call getaddrinfo through the dynamic linker, and the executable is
/// first in the global lookup scope. Everything except the sentinel is
/// forwarded to libc.
extern "C" int getaddrinfo(const char* node, const char* service,
                           const struct addrinfo* hints,
                           struct addrinfo** res) {
  if (node != nullptr && std::strstr(node, "hang.test") != nullptr &&
      (hints == nullptr || (hints->ai_flags & AI_NUMERICHOST) == 0)) {
    std::this_thread::sleep_for(std::chrono::seconds(60));
    return EAI_AGAIN;
  }
  using getaddrinfo_fn = int (*)(const char*, const char*,
                                 const struct addrinfo*, struct addrinfo**);
  static getaddrinfo_fn real =
      reinterpret_cast<getaddrinfo_fn>(dlsym(RTLD_NEXT, "getaddrinfo"));
  if (real == nullptr) return EAI_FAIL;
  return real(node, service, hints, res);
}

int open_fd_count() {
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) return -1;
  int count = 0;
  while (dirent* entry = ::readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") != 0 &&
        std::strcmp(entry->d_name, "..") != 0) {
      ++count;
    }
  }
  ::closedir(dir);
  return count;
}

// ---------------------------------------------------------------------------
// Local servers that fail (or answer) in the ways the directory can
// ---------------------------------------------------------------------------

class local_server {
 public:
  enum class mode { silent, garbage, http_ok };

  explicit local_server(mode how) : mode_(how) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    if (::listen(fd_, 32) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { accept_loop(); });
  }

  ~local_server() {
    stop_.store(true);
    if (fd_ >= 0) {
      // shutdown() wakes the blocked accept(); close() alone does not.
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  int port() const { return port_; }
  bool ok() const { return fd_ >= 0 || port_ > 0; }
  const std::string& last_request() const { return last_request_; }

 private:
  void accept_loop() {
    while (!stop_.load()) {
      const int conn = ::accept(fd_, nullptr, nullptr);
      if (conn < 0) return;
      serve(conn);
      ::close(conn);
    }
  }

  void serve(int conn) {
    if (mode_ == mode::garbage) {
      const char junk[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
      ::send(conn, junk, sizeof(junk) - 1, MSG_NOSIGNAL);
      return;
    }
    // A read timeout lets the silent mode notice stop_ while the client is
    // still waiting for a TLS ServerHello.
    timeval tv{};
    tv.tv_sec = 1;
    ::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string request;
    char buf[4096];
    while (!stop_.load()) {
      const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
      if (n < 0) {
        continue;  // EAGAIN from SO_RCVTIMEO
      }
      if (n == 0) return;
      request.append(buf, static_cast<size_t>(n));
      if (mode_ == mode::silent) continue;
      if (request.find("\r\n\r\n") != std::string::npos) break;
      if (request.size() > 65536) return;
    }
    if (mode_ != mode::http_ok) return;

    last_request_ = request;
    const char body[] = "{\"ok\":true}";
    char response[256];
    const int n = std::snprintf(
        response, sizeof(response),
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
        sizeof(body) - 1, body);
    ::send(conn, response, static_cast<size_t>(n), MSG_NOSIGNAL);
  }

  mode mode_;
  int fd_ = -1;
  int port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::string last_request_;
};

int unused_port() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  const int port = ntohs(addr.sin_port);
  ::close(fd);
  return port;
}

bool run_success_case(local_server& server) {
  molink::directory_http_request request;
  request.post = false;
  request.url = "http://127.0.0.1:" + std::to_string(server.port());
  request.path = "/v1/devices/heartbeat";
  request.query = "id=abc&port=1";
  request.timeout_ms = 2000;
  std::string body;
  std::string error;
  int status = 0;
  if (!molink::directory_http_execute(request, body, status, error)) {
    std::fprintf(stderr, "success case failed: %s\n", error.c_str());
    return false;
  }
  if (status != 200 || body != "{\"ok\":true}") {
    std::fprintf(stderr, "success case: status=%d body=%s\n", status,
                 body.c_str());
    return false;
  }
  const std::string& seen = server.last_request();
  if (seen.rfind("GET /v1/devices/heartbeat?id=abc&port=1 HTTP/1.1", 0) != 0 ||
      seen.find("host: 127.0.0.1") == std::string::npos) {
    std::fprintf(stderr, "success case: unexpected request:\n%s\n",
                 seen.c_str());
    return false;
  }
  return true;
}

int stress(local_server& silent, local_server& garbage, int refused_port) {
  molink::directory_http_request request;
  request.post = true;
  request.payload = "{}";
  request.timeout_ms = kRoundTimeoutMs;

  std::string body;
  std::string error;
  int status = 0;
  int failures = 0;
  for (int i = 0; i < kRounds; ++i) {
    if (i % 2 == 0) {
      // The resolver never answers this one.
      request.url = "https://hang.test";
      request.path = "/v1/devices/register";
    } else if (i % 4 == 1) {
      // Connection refused.
      request.url = "http://127.0.0.1:" + std::to_string(refused_port);
      request.path = "/v1/devices/register";
    } else if (i % 100 == 3) {
      // TCP accepted, TLS ServerHello never arrives -> handshake timeout.
      request.url = "https://127.0.0.1:" + std::to_string(silent.port());
      request.path = "/v1/devices/register";
    } else if (i % 100 == 7) {
      // TCP accepted, then plain HTTP -> TLS handshake failure.
      request.url = "https://127.0.0.1:" + std::to_string(garbage.port());
      request.path = "/v1/devices/register";
    } else if (i % 200 == 9) {
      // Routable-looking address that drops SYNs -> connect timeout.
      request.url = "http://192.0.2.1:81";
      request.path = "/v1/devices/register";
    } else {
      request.url = "http://127.0.0.1:" + std::to_string(refused_port);
      request.path = "/v1/devices/register";
    }
    body.clear();
    error.clear();
    status = 0;
    if (!molink::directory_http_execute(request, body, status, error)) {
      ++failures;
    }
    if ((i + 1) % 2000 == 0) {
      std::printf("round %d/%d failures=%d fds=%d\n", i + 1, kRounds, failures,
                  open_fd_count());
      std::fflush(stdout);
    }
  }
  // Every round in this mix is expected to fail; what matters is surviving it
  // and not leaking descriptors.
  if (failures != kRounds) {
    std::fprintf(stderr, "expected every round to fail, got %d/%d\n",
                 kRounds - failures, kRounds);
    return 1;
  }
  return 0;
}

}  // namespace

int main() {
  rlimit limit{};
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
    std::fprintf(stderr, "SKIP: getrlimit failed\n");
    return 77;
  }
  // Deliberately tiny: the pre-fix leak (~4 fds per failing attempt) exhausted
  // this in a few dozen rounds.
  rlimit lowered{};
  lowered.rlim_cur = 64;
  lowered.rlim_max = limit.rlim_max;
  if (setrlimit(RLIMIT_NOFILE, &lowered) != 0) {
    std::fprintf(stderr, "SKIP: setrlimit failed\n");
    return 77;
  }

  local_server silent(local_server::mode::silent);
  local_server garbage(local_server::mode::garbage);
  local_server http(local_server::mode::http_ok);
  if (!silent.ok() || !garbage.ok() || !http.ok()) {
    std::fprintf(stderr, "could not start the local servers\n");
    return 1;
  }

  if (!run_success_case(http)) return 1;

  const int baseline = open_fd_count();
  if (baseline < 0) {
    std::fprintf(stderr, "SKIP: /proc/self/fd is unavailable\n");
    return 77;
  }
  std::printf("baseline fds=%d, limit=%d\n", baseline,
              static_cast<int>(lowered.rlim_cur));

  const int refused_port = unused_port();
  if (stress(silent, garbage, refused_port) != 0) return 1;

  const int after = open_fd_count();
  std::printf("after %d rounds fds=%d (baseline %d)\n", kRounds, after,
              baseline);
  if (after < 0 || after > baseline + 8) {
    std::fprintf(stderr, "descriptor leak: %d -> %d\n", baseline, after);
    return 1;
  }
  std::printf("directory_http: %d failing rounds survived\n", kRounds);
  return 0;
}

#else

int main() {
  std::printf("SKIP: directory_http stress needs POSIX sockets\n");
  return 77;
}

#endif
