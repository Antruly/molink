// The "skip the server certificate check" switch.
//
// The directory can use a certificate the system trust store does not know
// (Cloudflare Origin CA on an intranet address, or a plain self-signed cert).
// The transport keeps PEER_STRICT unless the request sets `insecure_tls`, and
// that setting must also be part of the per-thread connection cache key: a
// reused keep-alive connection would otherwise keep the old verify mode.
//
// The first half checks the pure mapping; the second half runs a real
// self-signed TLS server (openssl req -x509 writes the certificate) and
// drives the actual request path:
//   strict      -> handshake fails,
//   insecure    -> request succeeds,
//   strict again on the same thread -> the cached connection is rebuilt and
//                the handshake fails (a missing cache-key check would reuse
//                the still-open insecure connection and wrongly succeed).

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include "net/directory_http.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

namespace {

namespace fs = std::filesystem;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

// ---------------------------------------------------------------------------
// Request-structure mapping, no TLS involved
// ---------------------------------------------------------------------------

void test_verify_mapping() {
  molink::directory_http_request request;
  expect(molink::directory_http_verify_peer(request),
         "a request verifies the peer by default");
  expect(!request.insecure_tls, "insecure_tls is off by default");

  request.insecure_tls = true;
  expect(!molink::directory_http_verify_peer(request),
         "insecure_tls turns the peer check off");

  request.insecure_tls = false;
  expect(molink::directory_http_verify_peer(request),
         "clearing the flag restores strict verification");
}

// ---------------------------------------------------------------------------
// A tiny HTTPS directory with a self-signed certificate
// ---------------------------------------------------------------------------

class tls_directory {
 public:
  tls_directory() = default;
  ~tls_directory() { stop(); }

  bool start(const std::string& cert_path, const std::string& key_path) {
    OPENSSL_init_ssl(0, nullptr);
    ctx_ = SSL_CTX_new(TLS_server_method());
    if (ctx_ == nullptr) return false;
    if (SSL_CTX_use_certificate_chain_file(ctx_, cert_path.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx_, key_path.c_str(),
                                    SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx_) != 1) {
      SSL_CTX_free(ctx_);
      ctx_ = nullptr;
      return false;
    }

    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd_, 16) != 0) {
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { accept_loop(); });
    return true;
  }

  int port() const { return port_; }

  void stop() {
    stop_.store(true);
    if (fd_ >= 0) {
      // shutdown() wakes the blocked accept(); close() alone does not.
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
    // The worker is gone, so no thread can call SSL_new on this context.
    if (ctx_ != nullptr) {
      SSL_CTX_free(ctx_);
      ctx_ = nullptr;
    }
  }

 private:
  void accept_loop() {
    while (!stop_.load()) {
      const int conn = ::accept(fd_, nullptr, nullptr);
      if (conn < 0) {
        if (stop_.load()) return;
        continue;
      }
      serve(conn);
      ::close(conn);
    }
  }

  /// Serve every request on this connection (keep-alive) until the client
  /// closes it, so the request cache finds a live connection to reuse.
  void serve(int conn) {
    timeval tv{};
    tv.tv_sec = 1;
    ::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    SSL* ssl = SSL_new(ctx_);
    if (ssl == nullptr) return;
    SSL_set_fd(ssl, conn);
    // A peer that rejects the certificate aborts the handshake; that is the
    // expected outcome for the strict attempts.
    if (SSL_accept(ssl) != 1) {
      SSL_free(ssl);
      return;
    }

    const char body[] = "{\"ok\":true}";
    const std::string response =
        std::string("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    "Content-Length: ") +
        std::to_string(sizeof(body) - 1) + "\r\n\r\n" + body;

    std::string request;
    char buf[4096];
    while (!stop_.load()) {
      const int n = SSL_read(ssl, buf, sizeof(buf));
      if (n <= 0) break;
      request.append(buf, static_cast<size_t>(n));
      const std::size_t end = request.find("\r\n\r\n");
      if (end == std::string::npos) continue;
      if (SSL_write(ssl, response.data(),
                    static_cast<int>(response.size())) <= 0) {
        break;
      }
      request.erase(0, end + 4);
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
  }

  SSL_CTX* ctx_ = nullptr;
  int fd_ = -1;
  int port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
};

/// Ask the openssl CLI for a throwaway self-signed certificate. Returns false
/// when the tool is missing or cannot write the files (the test then skips).
bool make_self_signed(const fs::path& dir, std::string& cert_path,
                      std::string& key_path) {
  cert_path = (dir / "cert.pem").string();
  key_path = (dir / "key.pem").string();
  const std::string command =
      "openssl req -x509 -newkey rsa:2048 -nodes -days 2 "
      "-subj /CN=127.0.0.1 "
      "-addext subjectAltName=IP:127.0.0.1,DNS:localhost "
      "-keyout '" + key_path + "' -out '" + cert_path + "' >/dev/null 2>&1";
  if (std::system(command.c_str()) != 0) return false;
  return fs::exists(cert_path) && fs::exists(key_path);
}

bool run_request(int port, bool insecure, bool expect_success,
                 const char* label) {
  molink::directory_http_request request;
  request.url = "https://127.0.0.1:" + std::to_string(port);
  request.path = "/healthz";
  request.timeout_ms = 4000;
  request.insecure_tls = insecure;

  std::string body;
  std::string error;
  int status = 0;
  const bool ok = molink::directory_http_execute(request, body, status, error);
  if (ok != expect_success) {
    std::fprintf(stderr, "%s: expected %s, got ok=%d status=%d error=%s\n",
                 label, expect_success ? "success" : "failure", ok ? 1 : 0,
                 status, error.c_str());
    return false;
  }
  if (expect_success && (status != 200 || body != "{\"ok\":true}")) {
    std::fprintf(stderr, "%s: status=%d body=%s\n", label, status,
                 body.c_str());
    return false;
  }
  if (!expect_success && error.empty()) {
    std::fprintf(stderr, "%s: failure without an error message\n", label);
    return false;
  }
  return true;
}

int run_end_to_end() {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir =
      fs::temp_directory_path() / ("molink-insecure-tls-" + std::to_string(stamp));
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    std::fprintf(stderr, "SKIP: could not create a temp directory\n");
    return 77;
  }

  std::string cert_path;
  std::string key_path;
  if (!make_self_signed(dir, cert_path, key_path)) {
    std::fprintf(stderr, "SKIP: could not run openssl req\n");
    fs::remove_all(dir, ec);
    return 77;
  }

  int result = 1;
  {
    tls_directory directory;
    if (!directory.start(cert_path, key_path)) {
      std::fprintf(stderr, "could not start the TLS directory\n");
    } else {
      // 1. Default policy rejects the self-signed certificate.
      result = run_request(directory.port(), false, false, "strict") ? 0 : 1;
      // 2. The opt-in accepts it and gets the fixed JSON.
      if (result == 0) {
        result = run_request(directory.port(), true, true, "insecure") ? 0 : 1;
      }
      // 3. Switching back on the same thread must rebuild the connection and
      //    fail again. A missing insecure_tls in the cache key would reuse
      //    the keep-alive connection from step 2 and succeed here.
      if (result == 0) {
        result = run_request(directory.port(), false, false, "strict again")
                     ? 0
                     : 1;
      }
    }
    directory.stop();
  }
  fs::remove_all(dir, ec);
  return result;
}

}  // namespace

int main() {
  test_verify_mapping();
  const int e2e = run_end_to_end();
  if (e2e == 77) {
    std::printf("%d checks, %d failures, e2e skipped\n", checks, failures);
    return failures == 0 ? 77 : 1;
  }
  if (e2e != 0) ++failures;
  ++checks;
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

#else

int main() {
  std::printf("SKIP: insecure_tls needs POSIX sockets\n");
  return 77;
}

#endif
