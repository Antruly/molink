#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/directory_http.h"
#include "net/id_register_diagnostics.h"

namespace molink {

class auth_state;

/// Status shown in the UI and returned by /api/state.
struct server_status {
  bool enabled = false;      ///< The remote-directory switch is on.
  bool using_default = false;///< No custom URL; the built-in directory is used.
  bool registered = false;   ///< This core has an ID from that server.
  bool online = false;       ///< A heartbeat succeeded recently.
  std::string url;           ///< Effective URL (empty when disabled).
  std::string custom_url;    ///< User-configured URL.
  std::string default_url;   ///< Built-in directory URL.
  std::string device_id;
  std::string display_id;
  /// Most recent failure, e.g.
  /// `id.register failed status=409 code=device_limit retry_in=30s attempt=3`.
  std::string last_error;
  /// ISO-8601 UTC time `last_error` was recorded; cleared on success.
  std::string last_error_at;
  /// Consecutive ID-registration failures; cleared on success.
  int consecutive_failures = 0;
  /// 9-character group code ("channel") issued by the directory.
  std::string domain;
  /// False when the code was revoked, e.g. its owner rotated it.
  bool domain_valid = false;
  uint64_t last_heartbeat_ms = 0;
};

/// How a directory ID is shown and copied: 3-3-3 groups ("M2T-8YN-HPJ").
/// Anything that is not nine alphanumerics comes back unchanged, so a caller
/// can pass an already-formatted or a foreign value through the same helper.
std::string format_device_display_id(const std::string& id);

/// The one ID this host is known by. Every surface -- `/api/device`,
/// `/api/state`, the home page and the logs -- calls this instead of deriving
/// an ID of its own: the directory's display id once registered (falling back
/// to its device id), otherwise the identity persisted on this machine.
std::string public_device_id(const std::string& local_device_id,
                             const server_status& status);

/// One device on the same domain code, as returned by the directory.
struct domain_peer {
  std::string id;
  std::string display_id;
  std::string name;
  std::string platform;
  std::string avatar;
  std::string host;
  int port = 0;
  bool online = false;
  uint64_t last_seen_ms = 0;
};

/// One ICE signaling session from the directory (see /v1/connect*).
struct signal_session_info {
  std::string connect_id;
  std::string from_id;
  std::string from_name;
  std::string offer;
  std::vector<std::string> from_candidates;
  std::string answer;
  std::vector<std::string> to_candidates;
  bool answered = false;
  bool closed = false;
  bool expired = false;
  std::uint64_t expires_ms = 0;
};

/// Runs in its own thread: registers this core with the configured directory,
/// sends a heartbeat every 30 seconds, and keeps the assigned ID in
/// server.json so a restart reuses it. The built-in directory is used when no
/// custom URL is configured and the remote-directory switch is on; HTTPS uses
/// strict certificate and hostname verification.
class server_client {
 public:
  server_client(std::shared_ptr<auth_state> auth,
                std::shared_ptr<std::atomic<int>> bound_port,
                std::string version);
  ~server_client();

  server_client(const server_client&) = delete;
  server_client& operator=(const server_client&) = delete;

  void start();
  /// LAN data ports advertised with registration/heartbeat so same-NAT peers
  /// can try a direct QUIC/TCP session before ICE or the relay.
  void set_data_ports(int quic_port, int tcp_port);
  /// Certificate advertised for same-NAT pinning (PEM + SHA-256 fingerprint).
  void set_tls_identity(std::string cert_pem, std::string fingerprint);
  void stop();
  server_status status() const;
  /// Wake the thread after settings changed (also detected by polling).
  void reconfigure();

  /// Join a code shared by another device ("join") or ask the directory for a
  /// fresh code owned by this device ("rotate"). A rotate revokes the code the
  /// device owned, so devices that joined it lose their group.
  bool set_domain(const std::string& action, const std::string& code,
                  std::string& err);
  /// Devices that currently share this device's domain code (self excluded).
  bool list_domain_devices(std::vector<domain_peer>& out, std::string& err);

  // ---- ICE signaling (P2P) ------------------------------------------------
  // These are synchronous HTTP calls; the P2P worker thread calls them. They
  // use the same directory URL, device ID/token and CA as register/heartbeat.
  bool signal_create(const std::string& target, const std::string& offer,
                     const std::vector<std::string>& candidates,
                     std::string& connect_id, std::string& error);
  bool signal_pending(std::vector<signal_session_info>& out, std::string& error);
  bool signal_answer(const std::string& connect_id, const std::string& answer,
                     const std::vector<std::string>& candidates,
                     std::string& error);
  bool signal_status(const std::string& connect_id,
                     signal_session_info& out, std::string& error);
  bool signal_candidates(const std::string& connect_id,
                         const std::vector<std::string>& candidates,
                         std::string& error);
  bool signal_close(const std::string& connect_id, std::string& error);

  /// GET /v1/devices through this device's directory credentials. The body is
  /// returned verbatim and `http_status` is the directory's status; the browser
  /// cannot do this itself because it would have to trust the directory's
  /// private CA and go cross-origin.
  bool directory_lookup(const std::string& query, std::string& body,
                        int& http_status, std::string& error);

  /// One relay endpoint advertised by the directory.
  struct relay_endpoint {
    std::string protocol;  ///< "tcp", "quic" or "websocket"
    std::string host;      ///< resolved address for stream endpoints
    int port = 0;
    bool secure = true;
  };
  /// Everything a relay transport needs: the WebSocket fallback URL, the
  /// per-session token, and the stream endpoints in preference order.
  struct relay_info {
    std::string url;
    std::string ca_path;
    std::string connect_id;
    std::string token;
    /// Directory/relay certificate advertised for pinning (PEM).
    std::string tls_cert;
    std::vector<relay_endpoint> endpoints;
  };

  /// One same-NAT direct endpoint from GET /v1/devices.
  struct device_lan_info {
    /// The host's self-reported LAN address (GET /v1/devices `address`).
    std::string address;
    /// The address to reach the host from outside its LAN: `host` from the
    /// public lookup, `peer_ip` from an older directory. Empty when the
    /// directory did not send either.
    std::string host;
    int port = 0;
    int quic_port = 0;
    int tcp_port = 0;
    std::string tls_cert;
    std::string tls_fingerprint;
  };
  /// Ask the directory for a target's LAN address and data ports. The
  /// directory only fills them when the requester shares the target's public
  /// address (or is on loopback).
  bool lookup_device(const std::string& id, device_lan_info& out,
                     std::string& error);

  /// Exchange the device token for per-session relay credentials. The
  /// directory lists the endpoints the same token opens (TCP now, QUIC as it
  /// lands); `relay_info::url` remains the WebSocket baseline.
  bool relay_create(const std::string& connect_id, relay_info& out,
                    std::string& error);

 private:
  struct signaling_credentials {
    std::string url;
    std::string device_id;
    std::string token;
  };
  signaling_credentials signaling_credentials_locked() const;
  void run();
  bool try_register(const std::string& url, const std::string& invite);
  bool try_heartbeat();
  bool request(bool post_method, const std::string& base_url,
               const std::string& path, const std::string& query,
               const std::string& payload, std::string& body,
               int& http_status, std::string& error,
               directory_http_result* detailed = nullptr);
  bool post(const std::string& base_url, const std::string& path,
            const std::string& query, const std::string& payload,
            std::string& body, int& http_status, std::string& error);
  bool get(const std::string& base_url, const std::string& path,
           const std::string& query, std::string& body, int& http_status,
           std::string& error);
  void set_state(bool registered, bool online, const std::string& error);
  /// Copy the diagnostics state into `status_` (and set the online flags).
  void apply_register_diagnostics(bool registered, bool online);
  /// The "not registered" error shown by callers, now carrying the reason the
  /// last registration attempt failed (when there is one).
  std::string registration_unavailable_error() const;
  bool load_credentials(const std::string& url);
  void save_credentials(const std::string& url);
  void clear_credentials();

  std::shared_ptr<auth_state> auth_;
  std::shared_ptr<std::atomic<int>> bound_port_;
  int quic_port_ = 0;
  int tcp_port_ = 0;
  std::string tls_cert_pem_;
  std::string tls_fingerprint_;
  std::string version_;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> reconfigure_{false};
  mutable std::mutex mutex_;
  /// Serialises server.json writes: the UI thread rotates a domain while the
  /// worker may save a heartbeat, and both use the same temporary file.
  std::mutex credentials_mutex_;
  /// libuvcpp's synchronous HTTP client is not safe to use from two threads at
  /// once (global TLS/loop state). The heartbeat thread and the P2P signaling
  /// worker share this directory client, so every request is serialised.
  std::mutex http_mutex_;
  server_status status_;
  id_register_diagnostics diagnostics_;
  std::string token_;
  std::string active_url_;
  uint64_t last_attempt_ms_ = 0;
  int failures_ = 0;
};

}  // namespace molink
