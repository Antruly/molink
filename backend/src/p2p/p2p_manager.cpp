#include "p2p/p2p_manager.h"

#include "p2p/relay_timing.h"

#include "net/endpoint.h"
#include "net/directory_stage.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fstream>
#include <future>
#include <memory>
#include <utility>

#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <ssl/uvcpp_ssl_context.h>
#include <uvcpp/uvcpp_config.h>
#if UVCPP_QUIC_ENABLE
#include <handle/uvcpp_loop.h>
#include <quic/uvcpp_quic_client.h>
#include <quic/uvcpp_quic_connection.h>
#endif

#ifndef MOLINK_HAVE_UDP_RELAY
#define MOLINK_HAVE_UDP_RELAY 1
#endif

#include "settings.h"
#include "transport/tls_pin.h"
#include "util.h"

namespace molink {
namespace {

constexpr uint64_t kConnectTimeoutMs = 20000;
constexpr int kPollIntervalMs = 500;

void plog(const std::string& message) {
  std::fprintf(stderr, "p2p: %s\n", message.c_str());
  std::fflush(stderr);
  const char* path = std::getenv("MOLINK_P2P_LOG");
  if (path == nullptr || *path == '\0') return;
  std::ofstream out(path, std::ios::app);
  if (out) out << message << "\n";
}

constexpr std::size_t kLanTcpBacklogBytes = 8u * 1024u * 1024u;

/// One token for the address family of a completed pair, so a log reader can
/// tell a native IPv6 path from an IPv4 one without parsing the address.
const char* family_label(const net::endpoint& endpoint) {
  switch (endpoint.family) {
    case net::address_family::ipv6:
      return "ipv6";
    case net::address_family::ipv4:
      return "ipv4";
    default:
      return "name";
  }
}

/// `p2p.path=direct_<family> remote=<host>:<port>` for the pair libjuice
/// selected. Two machines with a global IPv6 address meet on
/// `direct_ipv6` without STUN; an IPv4 pair keeps reading `direct_ipv4`.
std::string direct_path_line(const std::string& remote) {
  net::endpoint endpoint;
  const std::string family =
      net::parse_endpoint(remote, endpoint) ? family_label(endpoint) : "unknown";
  return "p2p.path=direct_" + family + " remote=" + remote;
}

std::shared_ptr<juice_transport> make_live_ice(
    const std::shared_ptr<ice_agent>& agent, const std::string& ip,
    unsigned int port) {
  auto transport = std::make_shared<juice_transport>(agent, ip, port);
  agent->set_session_state_handler([weak = std::weak_ptr<juice_transport>(transport)](int) {
    if (auto live = weak.lock()) {
      // The numeric code is the contract (web and native both branch on it);
      // the text stays for viewers that predate it.
      live->notify_closed(transport_close::ice_failed, "ICE path failed");
    }
  });
  return transport;
}

}  // namespace

/// One same-NAT direct attempt: QUIC first, TCP as the second rung. The
/// transport's closures capture this object, so it outlives the outgoing
/// entry after delivery.
struct p2p_manager::lan_attempt {
  std::string address;
  int quic_port = 0;
  int tcp_port = 0;
#if UVCPP_QUIC_ENABLE
  std::shared_ptr<uvcpp::uvcpp_ssl_context> tls;
  std::shared_ptr<uvcpp::uvcpp_quic_client> quic;
#endif
  std::shared_ptr<uvcpp::uvcpp_tcp_client> tcp;
  std::shared_ptr<uvcpp::uvcpp_ssl_context> tcp_tls;
  std::string ca_path;
  std::shared_ptr<stream_transport> link;
  std::deque<std::string> queue;
  std::size_t queued = 0;
  bool writing = false;
  bool closed = false;
};

p2p_manager::p2p_manager(uvcpp::uvcpp_loop* loop, post_fn post,
                         std::shared_ptr<server_client> server,
                         std::shared_ptr<session_registry> registry,
                         session_options options)
    : loop_(loop),
      post_(std::move(post)),
      server_(std::move(server)),
      registry_(std::move(registry)),
      options_(std::move(options)),
      pace_(options_.poll_pace ? options_.poll_pace
                               : std::make_shared<pending_pace>()) {
  // Cross-NAT connections need a server-reflexive candidate; a client that
  // only gathers host candidates cannot be reached through two NATs. Default
  // to a public STUN server so remote installs work out of the box;
  // MOLINK_STUN_HOST=none disables it, and any other value overrides it.
  const char* stun = std::getenv("MOLINK_STUN_HOST");
  if (stun != nullptr && *stun != '\0') {
    stun_host_ = stun;
  } else {
    stun_host_ = "stun.miwifi.com";
  }
  if (stun_host_ == "none" || stun_host_ == "off" || stun_host_ == "0") {
    stun_host_.clear();
  }
  const char* stun_port = std::getenv("MOLINK_STUN_PORT");
  if (stun_port != nullptr) {
    const int parsed = std::atoi(stun_port);
    if (parsed > 0 && parsed <= 65535) {
      stun_port_ = static_cast<uint16_t>(parsed);
    }
  }
}

p2p_manager::~p2p_manager() {
  alive_->store(false);
  stop();
}

void p2p_manager::start() {
  if (running_.exchange(true)) return;
  // A session ending opens the fast poll window from whichever thread tears
  // the session down; wake the worker so the next pending poll starts now
  // rather than at the housekeeping tick.
  pace_->set_wake([this] {
    plog("session ended: fast pending poll window open");
    poll_now_.store(true);
    task_cv_.notify_all();
  });
  plog("signaling worker starting");
  worker_ = std::thread([this] { worker_loop(); });
}

void p2p_manager::stop() {
  if (!running_.exchange(false)) {
    if (worker_.joinable()) worker_.join();
    return;
  }
  task_cv_.notify_all();
  if (worker_.joinable()) worker_.join();

  // Close the ICE sockets on the loop thread while it is still running.
  if (post_) {
    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    post_([this, done] {
      outgoing_.clear();
      incoming_.clear();
      done->set_value();
    });
    future.wait_for(std::chrono::seconds(2));
  }
}

void p2p_manager::enqueue(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(task_mutex_);
    tasks_.push_back(std::move(task));
  }
  task_cv_.notify_one();
}

void p2p_manager::worker_loop() {
  plog("signaling worker entered");
  std::string last_pending_error;
  uint64_t last_pending_ms = 0;
  int pending_failures = 0;
  uint64_t pending_retry_at_ms = 0;
  bool fast_logged = false;
  while (running_.load()) {
    const uint64_t tick_ms = now_ms();
    const uint64_t pending_interval = pace_->interval_ms(tick_ms);
    // A fast window asks for polls every 250 ms, but the worker still wakes
    // for housekeeping every 500 ms. Sleep only as long as the next pending
    // poll, so a reconnect is noticed in a quarter of the idle delay.
    uint64_t wait_ms = kPollIntervalMs;
    if (last_pending_ms != 0 && tick_ms >= last_pending_ms &&
        tick_ms - last_pending_ms < pending_interval) {
      wait_ms = std::min<uint64_t>(wait_ms,
                                   pending_interval - (tick_ms - last_pending_ms));
    }
    if (pending_retry_at_ms != 0 && pending_retry_at_ms > tick_ms) {
      wait_ms = std::min<uint64_t>(wait_ms, pending_retry_at_ms - tick_ms);
    }
    std::unique_lock<std::mutex> lock(task_mutex_);
    task_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [this] {
      return !tasks_.empty() || !running_.load() || poll_now_.load();
    });
    while (!tasks_.empty()) {
      auto task = std::move(tasks_.front());
      tasks_.pop_front();
      lock.unlock();
      task();
      lock.lock();
    }
    lock.unlock();
    if (!running_.load()) break;

    const uint64_t now = now_ms();
    std::vector<signal_session_info> pending;
    std::string error;
    // Re-read the pace after the wait: the fast window can open while the
    // worker sleeps, and a close that arrived between polls leaves a latch
    // instead of a lost notification. Either way this poll runs now, and the
    // interval it reports matches the window in force at this moment (not the
    // one the sleep was planned under).
    const bool woke = poll_now_.exchange(false);
    const uint64_t poll_interval = pace_->interval_ms(now);
    // After a failure the next poll is pushed out instead of hammering a
    // directory that is timing out: 1 s, 2 s, 4 s, 8 s, capped at 15 s. A
    // healthy poll, or an explicit wake (a session just ended), resets it.
    if (woke) pending_retry_at_ms = 0;
    const bool poll_due =
        woke || last_pending_ms == 0 || now - last_pending_ms >= poll_interval;
    if (poll_due && pending_retry_at_ms != 0 && now < pending_retry_at_ms) {
      post_([this] { sweep(); });
      continue;
    }
    const bool poll_pending = poll_due;
    // How long this poll waited past the previous one. A reconnect that lands
    // mid-cycle shows up here as the remainder, which is what separates a slow
    // relay from a slow poll when only the welcome time is known.
    const uint64_t poll_gap_ms =
        last_pending_ms != 0 && now > last_pending_ms ? now - last_pending_ms
                                                      : 0;
    if (poll_pending) last_pending_ms = now;
    const bool fast_window = poll_interval == pending_pace::kFastIntervalMs;
    if (fast_window != fast_logged) {
      fast_logged = fast_window;
      plog(fast_window ? "pending poll: fast window, 250 ms"
                       : "pending poll: idle, 1000 ms");
    }
    if (poll_pending && server_->signal_pending(pending, error)) {
      pending_failures = 0;
      pending_retry_at_ms = 0;
      last_pending_error.clear();
      if (!pending.empty()) {
        plog("pending sessions: " + std::to_string(pending.size()) +
             " (after " + std::to_string(poll_gap_ms) + " ms of a " +
             std::to_string(poll_interval) + " ms cycle)");
      }
      for (const signal_session_info& session : pending) {
        if (session.connect_id.empty()) continue;
        {
          std::lock_guard<std::mutex> seen_lock(seen_mutex_);
          if (!seen_incoming_.insert(session.connect_id).second) continue;
        }
        post_([this, session] { start_incoming(session); });
      }
    } else if (poll_pending) {
      // A bare "server request failed (-104)" was the only symptom of a
      // directory whose TLS handshake stalled. Prefix the stage that failed
      // (dns / tcp / tls / tls_cert / send) and a short code, then back off so
      // a directory that is timing out is not retried every cycle.
      ++pending_failures;
      const int delay_ms = net::pending_backoff_ms(pending_failures);
      if (delay_ms > 0) pending_retry_at_ms = now + delay_ms;
      const std::string line = net::pending_failure_line(error);
      if (line != last_pending_error) {
        plog("pending poll: " + line +
             (delay_ms > 0 ? " retry_in=" + std::to_string(delay_ms) + "ms"
                           : std::string()));
        last_pending_error = line;
      }
    }

    std::vector<outgoing_poll> poll;
    {
      std::lock_guard<std::mutex> poll_lock(outgoing_mutex_);
      for (const auto& entry : outgoing_poll_) poll.push_back(entry.second);
    }
    for (const outgoing_poll& entry : poll) {
      signal_session_info status;
      std::string status_error;
      if (!server_->signal_status(entry.connect_id, status, status_error)) {
        continue;
      }
      post_([this, id = entry.id, status] { handle_status(id, status); });
    }

    post_([this] { sweep(); });
  }
}

void p2p_manager::refresh_stun() {
  const app_settings settings = load_settings();
  std::string value = settings.stun_server;
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' ||
          value.back() == '\r' || value.back() == '\n')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t')) {
    ++start;
  }
  value = value.substr(start);
  if (value.empty()) return;  // keep the env/default chosen at startup
  if (value == "none" || value == "off" || value == "0") {
    stun_host_.clear();
    return;
  }
  std::string host = value;
  uint16_t port = stun_port_ == 0 ? 3478 : stun_port_;
  const std::size_t colon = value.rfind(':');
  if (colon != std::string::npos && value.find(':') == colon) {
    host = value.substr(0, colon);
    const int parsed = std::atoi(value.c_str() + colon + 1);
    if (parsed > 0 && parsed <= 65535) {
      port = static_cast<uint16_t>(parsed);
    }
  }
  if (!host.empty()) {
    stun_host_ = host;
    stun_port_ = port;
  }
}

void p2p_manager::sweep() {
  const uint64_t now = now_ms();
  for (auto it = outgoing_.begin(); it != outgoing_.end();) {
    if (!it->second.finished && now > it->second.created_ms &&
        now - it->second.created_ms > kConnectTimeoutMs) {
      const uint64_t id = it->first;
      ++it;
      finish_outgoing(id, "ICE timed out");
      continue;
    }
    ++it;
  }
  for (auto it = incoming_.begin(); it != incoming_.end();) {
    if (!it->second.finished && now > it->second.created_ms &&
        now - it->second.created_ms > kConnectTimeoutMs) {
      const std::string id = it->first;
      ++it;
      finish_incoming(id, "ICE timed out");
      continue;
    }
    ++it;
  }
}

std::shared_ptr<ice_agent> p2p_manager::make_agent() {
  return std::make_shared<ice_agent>(loop_);
}

void p2p_manager::connect(const std::string& target, bool relay_only,
                          ready_fn ready, error_fn error) {
  refresh_stun();
  if (target.empty()) {
    error("target device id is empty");
    return;
  }
  const char* compat = std::getenv("MOLINK_RELAY_ONLY");
  relay_only = relay_only || (compat && std::strcmp(compat, "1") == 0);
  const uint64_t id = next_outgoing_++;
  plog("connecting to " + target + (relay_only ? " (relay only)" : ""));
  outgoing entry;
  entry.target = target;
  entry.created_ms = now_ms();
  entry.ready = std::move(ready);
  entry.error = std::move(error);
  entry.relay_only = relay_only;
  if (!relay_only) entry.agent = make_agent();
  outgoing_.emplace(id, std::move(entry));

  // Same-NAT direct path: ask the directory for the target's LAN address and
  // data ports. Only a private address is worth trying before the public one;
  // the directory fills it for a requester behind the same public IP, and a
  // deployment can publish one for clients on the same network.
  // `relay=only` means the user asked for a relayed path, so do not bypass it.
  if (!relay_only) enqueue([this, id, target] {
    server_client::device_lan_info info;
    std::string error;
    if (!server_->lookup_device(target, info, error)) {
      plog("lan lookup failed: " + error);
      return;
    }
    if (info.address.empty()) return;
    if (!is_lan_address(info.address)) {
      // 目录可能把公网地址塞进 address（旧版本、或部署方配置错误），
      // 拿它当局域网地址去连只会多等一次超时。
      plog("lan-first: " + info.address +
           " is not a private address; using the ordinary path");
      return;
    }
    if (info.quic_port <= 0 && info.tcp_port <= 0) {
      plog("lan-first: no direct data ports; using the ordinary path");
      return;
    }
    directory_device_info device;
    device.lan = info.address;
    device.host = info.host;
    device.port = info.port;
    const device_connect_plan plan = make_device_connect_plan(device);
    plog("lan-first: trying " + host_port_text(plan.lan_host, plan.port) +
         " before " + host_port_text(plan.wan_host, plan.port));
    post_([this, id, info] { start_lan_direct(id, info); });
  });

  if (relay_only) {
    // No ICE: create the signaling session only so both sides can obtain a
    // relay token and pair. The offer is a placeholder; the target's ICE will
    // not complete, which is fine because this side never uses it.
    enqueue([this, id, target] {
      std::string connect_id;
      std::string error;
      if (!server_->signal_create(target, "v=0", {}, connect_id, error)) {
        plog("signal_create failed: " + error);
        post_([this, id, error] { finish_outgoing(id, error); });
        return;
      }
      plog("relay-only connect id " + connect_id);
      post_([this, id, connect_id] {
        auto found = outgoing_.find(id);
        if (found == outgoing_.end() || found->second.finished) return;
        found->second.connect_id = connect_id;
      });
      server_client::relay_info info;
      if (!server_->relay_create(connect_id, info, error)) {
        plog("relay_create failed: " + error);
        post_([this, id, error] { finish_outgoing(id, error); });
        return;
      }
      plog("relay url " + info.url.substr(0, info.url.find('?')));
      post_([this, id, info = std::move(info)]() mutable {
        start_relay_outgoing(id, std::move(info));
      });
    });
    return;
  }

  std::shared_ptr<ice_agent> agent;
  {
    auto found = outgoing_.find(id);
    if (found == outgoing_.end()) return;
    agent = found->second.agent;
  }
  agent->set_handlers(
      [this, id](const std::string& sdp) {
        auto it = outgoing_.find(id);
        if (it != outgoing_.end()) it->second.candidates.push_back(sdp);
      },
      [this, id] {
        auto it = outgoing_.find(id);
        if (it == outgoing_.end()) return;
        const std::string offer = it->second.agent->local_description();
        const std::vector<std::string> candidates = it->second.candidates;
        const std::string target = it->second.target;
        plog("gathered " + std::to_string(candidates.size()) +
             " candidate(s), signaling " + target);
        enqueue([this, id, target, offer, candidates] {
          std::string connect_id;
          std::string error;
          if (!server_->signal_create(target, offer, candidates, connect_id,
                                      error)) {
            plog("signal_create failed: " + error);
            post_([this, id, error] { finish_outgoing(id, error); });
            return;
          }
          plog("connect id " + connect_id);
          post_([this, id, connect_id] {
            auto entry = outgoing_.find(id);
            if (entry == outgoing_.end() || entry->second.finished) return;
            entry->second.connect_id = connect_id;
            std::lock_guard<std::mutex> lock(outgoing_mutex_);
            outgoing_poll_[id] = outgoing_poll{id, connect_id,
                                               entry->second.created_ms};
          });
          // Relay first: open the data path in parallel with hole punching.
          server_client::relay_info info;
          if (!server_->relay_create(connect_id, info, error)) {
            plog("relay unavailable: " + error);
            return;
          }
          post_([this, id, info = std::move(info)]() mutable {
            start_relay_outgoing(id, std::move(info));
          });
        });
      },
      [this, id](int state) {
        if (state == JUICE_STATE_COMPLETED) {
          plog("outgoing state completed");
          deliver_outgoing(id);
        } else if (state == JUICE_STATE_FAILED) {
          plog("outgoing ICE failed");
          finish_outgoing(id, "ICE failed");
        }
      },
      nullptr);

  std::string start_error;
  if (!agent->start(stun_host_, stun_port_, start_error)) {
    finish_outgoing(id, start_error);
  }
}


namespace {

/// A relay endpoint whose host is a name may resolve to both families, and the
/// ladder gives each endpoint exactly one try. A directory that is IPv4-only
/// but whose name carries an AAAA record then fails every attempt on an address
/// the server never bound (`relay_connect_failed_-111`), which reads as "the
/// relay is broken" when only the address family was wrong. Prefer the IPv4
/// literal for names so the first attempt uses the family the directory itself
/// was reached over; literals are left untouched.
std::string prefer_ipv4_literal(const std::string& host) {
  if (host.empty()) return host;
  if (host.front() == '[' || host.find(':') != std::string::npos) return host;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* result = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr)
    return host;
  char text[INET_ADDRSTRLEN] = {0};
  std::string out = host;
  if (result->ai_addr != nullptr &&
      inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr,
                text, sizeof(text)) != nullptr) {
    out = text;
  }
  freeaddrinfo(result);
  return out;
}

}  // namespace

std::shared_ptr<relay_session> p2p_manager::make_relay(
    const server_client::relay_info& info) {
  // One factory per advertised endpoint. The directory's relative order is
  // kept, except that QUIC endpoints move to the front (see
  // order_relay_endpoints): the control stream prefers QUIC, and the ladder
  // still falls through to TCP, HTTP3 or WebSocket when QUIC fails.
  std::vector<server_client::relay_endpoint> endpoints = info.endpoints;
  order_relay_endpoints(endpoints);
  std::vector<relay_ladder::factory> factories;
  uvcpp::uvcpp_loop* loop = loop_;
  post_fn post = post_;
  // The directory can advertise relay endpoints by its IPv6 literal while it
  // only listens on IPv4 (`relay_connect_failed_-111` on every family-specific
  // attempt). `info.url` is the endpoint that actually answered the relay
  // create call, so its host is known-good: use it whenever an advertised
  // endpoint is an IPv6 literal.
  std::string reachable_host;
  {
    std::string url = info.url;
    const std::size_t scheme = url.find("://");
    if (scheme != std::string::npos) url.erase(0, scheme + 3);
    const std::size_t slash = url.find('/');
    if (slash != std::string::npos) url.erase(slash);
    const std::size_t at = url.rfind('@');
    if (at != std::string::npos) url.erase(0, at + 1);
    if (!url.empty() && url.front() == '[') {
      const std::size_t close = url.find(']');
      if (close != std::string::npos) url = url.substr(1, close - 1);
    } else {
      const std::size_t colon = url.rfind(':');
      if (colon != std::string::npos) url.erase(colon);
    }
    reachable_host = url;
  }
  for (server_client::relay_endpoint& endpoint : endpoints) {
    if (endpoint.host.find(':') != std::string::npos &&
        !reachable_host.empty() && reachable_host.find(':') == std::string::npos) {
      endpoint.host = reachable_host;
    }
    endpoint.host = prefer_ipv4_literal(endpoint.host);
    if (endpoint.protocol == "quic" && endpoint.port > 0 &&
        !endpoint.host.empty()) {
      plog("relay endpoint quic " + endpoint.host + ":" +
           std::to_string(endpoint.port));
      factories.push_back([endpoint, info, loop, post] {
        return std::make_shared<quic_relay_transport>(
            endpoint.host, endpoint.port, info.connect_id, info.token,
            info.ca_path, loop, post);
      });
    } else if (endpoint.protocol == "tcp" && endpoint.port > 0 &&
               !endpoint.host.empty()) {
      plog("relay endpoint tcp " + endpoint.host + ":" +
           std::to_string(endpoint.port));
      factories.push_back([endpoint, info, loop, post] {
        return std::make_shared<relay_stream_transport>(
            "tcp", endpoint.host, endpoint.port, info.connect_id, info.token,
            info.ca_path, endpoint.secure, loop, post);
      });
#if MOLINK_HAVE_H3_WS
    } else if (endpoint.protocol == "http3" && endpoint.port > 0 &&
               !endpoint.host.empty()) {
      // libuvcpp 1.8.8 bounds an extended-CONNECT stream's outbound queue
      // (UV_ENOBUFS past 4 MiB), so the endpoint is safe to use again; server
      // 0.3.5 advertises it for the relay ladder.
      plog("relay endpoint http3 " + endpoint.host + ":" +
           std::to_string(endpoint.port));
      factories.push_back([endpoint, info, loop, post] {
        return std::make_shared<h3_relay_transport>(
            endpoint.host, endpoint.port, info.connect_id, info.token,
            info.ca_path, loop, post);
      });
#endif
#if MOLINK_HAVE_H2_WS
    } else if (endpoint.protocol == "http2" && endpoint.port > 0 &&
               !endpoint.host.empty()) {
      plog("relay endpoint http2 " + endpoint.host + ":" +
           std::to_string(endpoint.port));
      factories.push_back([endpoint, info, loop, post] {
        return std::make_shared<h2_relay_transport>(
            endpoint.host, endpoint.port, info.connect_id, info.token,
            info.ca_path, endpoint.secure, loop, post);
      });
#endif
#if MOLINK_HAVE_UDP_RELAY
    } else if (endpoint.protocol == "udp" && endpoint.port > 0 &&
               !endpoint.host.empty()) {
      plog("relay endpoint udp " + endpoint.host + ":" +
           std::to_string(endpoint.port));
      factories.push_back([endpoint, info, loop, post] {
        return std::make_shared<udp_relay_transport>(
            endpoint.host, endpoint.port, info.connect_id, info.token, loop,
            post);
      });
#endif
    } else if (endpoint.protocol == "websocket") {
      factories.push_back([info, post] {
        return std::make_shared<relay_transport>(info.url, info.ca_path, post);
      });
    }
  }
  if (factories.empty()) {
    factories.push_back([info, post] {
      return std::make_shared<relay_transport>(info.url, info.ca_path, post);
    });
  }
  return std::make_shared<relay_ladder>(loop_, std::move(factories));
}

void p2p_manager::abort_attempt(
    const std::shared_ptr<lan_attempt>& attempt) {
  if (!attempt || attempt->closed) return;
  attempt->closed = true;
  attempt->queue.clear();
  attempt->queued = 0;
#if UVCPP_QUIC_ENABLE
  if (attempt->quic && attempt->quic->connection() != nullptr) {
    attempt->quic->connection()->close();
  }
#endif
  if (attempt->tcp) attempt->tcp->close();
}

void p2p_manager::abort_lan(outgoing& entry) {
  std::shared_ptr<lan_attempt> attempt = entry.lan;
  entry.lan.reset();
  abort_attempt(attempt);
}

void p2p_manager::lan_fail(const std::shared_ptr<lan_attempt>& attempt,
                           const std::string& reason) {
  if (!attempt || attempt->closed) return;
  attempt->closed = true;
  attempt->queue.clear();
  attempt->queued = 0;
#if UVCPP_QUIC_ENABLE
  if (attempt->quic && attempt->quic->connection() != nullptr) {
    // on_close reports peer_closed through the transport's callbacks.
    attempt->quic->connection()->close();
    return;
  }
#endif
  if (attempt->tcp) {
    std::shared_ptr<uvcpp::uvcpp_tcp_client> tcp = attempt->tcp;
    // Defer: peer_closed runs the session's close handler synchronously, and
    // this may be called from inside a send.
    tcp->close([attempt, reason] {
      if (attempt->link) attempt->link->peer_closed(reason);
    });
    return;
  }
  if (attempt->link) attempt->link->peer_closed(reason);
}

void p2p_manager::lan_tcp_pump(const std::shared_ptr<lan_attempt>& attempt) {
  if (!attempt || attempt->writing || attempt->queue.empty() ||
      attempt->closed || !attempt->tcp) {
    return;
  }
  auto chunk = std::make_shared<std::string>(std::move(attempt->queue.front()));
  attempt->queue.pop_front();
  const std::size_t size = chunk->size();
  attempt->writing = true;
  std::shared_ptr<std::atomic<bool>> alive = alive_;
  const int status = attempt->tcp->write(
      chunk->data(), chunk->size(),
      [this, alive, attempt, chunk, size](int write_status) {
        if (!alive->load()) return;
        attempt->writing = false;
        attempt->queued -= size;
        if (write_status != 0) {
          lan_fail(attempt, "LAN TCP write failed");
          return;
        }
        lan_tcp_pump(attempt);
      });
  if (status != 0) {
    attempt->writing = false;
    attempt->queued -= size;
    lan_fail(attempt, "LAN TCP write failed");
  }
}

void p2p_manager::start_lan_direct(uint64_t id,
                                   server_client::device_lan_info info) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished ||
      it->second.delivered) {
    return;
  }
  if (info.address.empty()) return;
  auto attempt = std::make_shared<lan_attempt>();
  attempt->address = info.address;
  attempt->quic_port = info.quic_port;
  attempt->tcp_port = info.tcp_port;
  if (!info.tls_cert.empty()) {
    pinned_certificate pin =
        pin_certificate(info.tls_cert, info.tls_fingerprint);
    if (!pin.ok()) {
      plog("lan certificate rejected: " + pin.error);
      return;
    }
    attempt->ca_path = pin.ca_path;
    plog("lan pinned certificate " + pin.fingerprint);
  }
  it->second.lan = attempt;
  // MOLINK_LAN_TCP=1 forces the LAN leg over TCP. The QUIC leg is faster but
  // interop with a differently built peer can close the connection right after
  // the handshake; this lets a deployment (or the native shell) fall back.
  const char* lan_tcp = std::getenv("MOLINK_LAN_TCP");
  const bool force_tcp =
      lan_tcp != nullptr &&
      (std::strcmp(lan_tcp, "1") == 0 || std::strcmp(lan_tcp, "on") == 0);
  if (info.quic_port > 0 && !(force_tcp && info.tcp_port > 0)) {
    start_lan_quic(id, attempt);
  } else if (info.tcp_port > 0) {
    start_lan_tcp(id, attempt);
  }
}

void p2p_manager::start_lan_quic(
    uint64_t id, const std::shared_ptr<lan_attempt>& attempt) {
#if !UVCPP_QUIC_ENABLE
  (void)id;
  start_lan_tcp(id, attempt);
#else
  if (!attempt || attempt->closed) return;
  attempt->tls = std::make_shared<uvcpp::uvcpp_ssl_context>(
      uvcpp::tls_mode::CLIENT);
  // No authenticated fingerprint yet: the LAN lookup rides plain HTTP. This is
  // encrypted but not peer-verified, like the direct /ws/direct QUIC path.
  if (!attempt->ca_path.empty() &&
      attempt->tls->load_ca_file(attempt->ca_path)) {
    attempt->tls->set_verify_mode(uvcpp::tls_verify_mode::PEER);
  } else {
    attempt->tls->set_verify_mode(uvcpp::tls_verify_mode::NONE);
  }
  attempt->tls->set_alpn_protos({"molink"});
  attempt->quic = std::make_shared<uvcpp::uvcpp_quic_client>(loop_);
  attempt->quic->set_ssl_context(attempt->tls.get());
  attempt->quic->set_alpn_protos({"molink"});
  std::shared_ptr<std::atomic<bool>> alive = alive_;
  const int status = attempt->quic->connect(
      attempt->address.c_str(), attempt->quic_port,
      [this, alive, id, attempt](int connect_status) {
        if (alive->load()) on_lan_quic(id, attempt, connect_status);
      });
  if (status != 0) {
    plog("lan quic start failed (" + std::to_string(status) + ")");
    start_lan_tcp(id, attempt);
  }
#endif
}

void p2p_manager::on_lan_quic(uint64_t id,
                              const std::shared_ptr<lan_attempt>& attempt,
                              int status) {
#if UVCPP_QUIC_ENABLE
  if (!attempt || attempt->closed) return;
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished ||
      it->second.delivered) {
    attempt->closed = true;
    if (attempt->quic && attempt->quic->connection() != nullptr) {
      attempt->quic->connection()->close();
    }
    return;
  }
  uvcpp::uvcpp_quic_connection* connection =
      attempt->quic ? attempt->quic->connection() : nullptr;
  if (status != 0 || connection == nullptr) {
    plog("lan quic failed (" + std::to_string(status) + ")");
    if (connection != nullptr) connection->close();
    start_lan_tcp(id, attempt);
    return;
  }
  const int64_t stream_id = connection->open_stream(true);
  if (stream_id < 0) {
    plog("lan quic open_stream failed");
    connection->close();
    start_lan_tcp(id, attempt);
    return;
  }
  auto link = std::make_shared<stream_transport>(
      [attempt, connection, stream_id](const uint8_t* data, std::size_t len) {
        if (attempt->closed || !attempt->quic) return false;
        return connection->write_stream(
                   stream_id, reinterpret_cast<const char*>(data), len,
                   false) == 0;
      },
      [attempt, connection](int, const std::string&) {
        attempt->closed = true;
        connection->close();
      },
      "quic", attempt->address,
      static_cast<unsigned int>(attempt->quic_port));
  attempt->link = link;

  uvcpp::uvcpp_quic_connection::callbacks callbacks;
  callbacks.on_read = [attempt](uvcpp::uvcpp_quic_connection&, int64_t,
                                const uvcpp::net_read_result& result) {
    if (attempt->closed || !attempt->link) return;
    if (result.event == uvcpp::net_read_event::DATA) {
      attempt->link->feed(
          reinterpret_cast<const uint8_t*>(result.data), result.size);
    } else {
      attempt->link->peer_closed("LAN QUIC stream closed");
    }
  };
  callbacks.on_close = [attempt](uvcpp::uvcpp_quic_connection&, int code) {
    if (attempt->link) {
      attempt->link->peer_closed("LAN QUIC connection closed (" +
                                 std::to_string(code) + ")");
    }
  };
  connection->set_callbacks(callbacks);
  deliver_lan(id, attempt, link);
#endif
}

void p2p_manager::start_lan_tcp(
    uint64_t id, const std::shared_ptr<lan_attempt>& attempt) {
  if (!attempt || attempt->closed) return;
  if (attempt->tcp_port <= 0) {
    plog("lan direct failed: no TCP endpoint");
    return;
  }
  if (attempt->tcp) return;
  attempt->tcp = std::make_shared<uvcpp::uvcpp_tcp_client>(loop_);
#if UVCPP_OPENSSL_ENABLE
  attempt->tcp_tls = std::make_shared<uvcpp::uvcpp_ssl_context>(
      uvcpp::tls_mode::CLIENT);
  if (!attempt->ca_path.empty() &&
      attempt->tcp_tls->load_ca_file(attempt->ca_path)) {
    attempt->tcp_tls->set_verify_mode(uvcpp::tls_verify_mode::PEER);
  } else {
    attempt->tcp_tls->set_verify_mode(uvcpp::tls_verify_mode::NONE);
  }
  if (attempt->tcp->enable_tls(attempt->tcp_tls.get()) != 0) {
    plog("lan tcp TLS setup failed");
    attempt->tcp.reset();
    attempt->tcp_tls.reset();
    return;
  }
#else
  plog("lan tcp needs a TLS-enabled build");
  attempt->tcp.reset();
  return;
#endif
  std::shared_ptr<std::atomic<bool>> alive = alive_;
  const int status = attempt->tcp->connect(
      attempt->address.c_str(), attempt->tcp_port,
      [this, alive, id, attempt](int connect_status) {
        if (alive->load()) on_lan_tcp(id, attempt, connect_status);
      });
  if (status != 0) {
    plog("lan tcp start failed (" + std::to_string(status) + ")");
    attempt->tcp.reset();
  }
}

void p2p_manager::on_lan_tcp(uint64_t id,
                             const std::shared_ptr<lan_attempt>& attempt,
                             int status) {
  if (!attempt || attempt->closed || !attempt->tcp) return;
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished ||
      it->second.delivered) {
    attempt->closed = true;
    attempt->tcp->close();
    return;
  }
  if (status != 0) {
    plog("lan tcp failed (" + std::to_string(status) + ")");
    return;
  }
  auto link = std::make_shared<stream_transport>(
      [this, attempt](const uint8_t* data, std::size_t len) {
        if (attempt->closed || !attempt->tcp) return false;
        if (attempt->queued + len > kLanTcpBacklogBytes) {
          lan_fail(attempt, "LAN TCP backlog exceeded");
          return false;
        }
        attempt->queue.emplace_back(reinterpret_cast<const char*>(data), len);
        attempt->queued += len;
        lan_tcp_pump(attempt);
        return true;
      },
      [attempt](int, const std::string&) {
        attempt->closed = true;
        if (attempt->tcp) attempt->tcp->close();
      },
      "tcp", attempt->address,
      static_cast<unsigned int>(attempt->tcp_port));
  attempt->link = link;

  attempt->tcp->set_on_close([attempt] {
    attempt->closed = true;
    if (attempt->link) attempt->link->peer_closed("LAN TCP closed");
  });
  attempt->tcp->read_start_events(
      [attempt](uvcpp::uvcpp_tcp_client&, const uvcpp::net_read_result& r) {
        if (r.event != uvcpp::net_read_event::DATA) return;
        if (!attempt->closed && attempt->link) {
          attempt->link->feed(reinterpret_cast<const uint8_t*>(r.data),
                              r.size);
        }
      });
  plog("lan tcp connected " + attempt->address + ":" +
       std::to_string(attempt->tcp_port));
  deliver_lan(id, attempt, link);
}

void p2p_manager::deliver_lan(uint64_t id,
                              const std::shared_ptr<lan_attempt>& attempt,
                              std::shared_ptr<stream_transport> link) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished) {
    abort_attempt(attempt);
    return;
  }
  if (it->second.delivered) {
    abort_lan(it->second);
    return;
  }
  outgoing& entry = it->second;
  entry.delivered = true;
  if (entry.agent) entry.agent->close();
  if (entry.relay) {
    entry.relay->close(transport_close::normal, "LAN direct session");
  }
  entry.relay.reset();
  entry.switcher.reset();
  {
    std::lock_guard<std::mutex> lock(outgoing_mutex_);
    outgoing_poll_.erase(id);
  }
  const std::string target = entry.target;
  const std::string protocol = link->name();
  ready_fn ready = std::move(entry.ready);
  entry.ready = nullptr;
  outgoing_.erase(it);
  plog("lan direct " + protocol + " ready for " + target);
  if (ready) ready(link);
}

void p2p_manager::start_relay_outgoing(uint64_t id,
                                       server_client::relay_info info) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished) return;
  plog("relay start outgoing " + it->second.target);
  auto relay = make_relay(info);
  auto switcher = std::make_shared<switchable_transport>(relay);
  it->second.relay = relay;
  it->second.switcher = switcher;
  relay->set_ready_handler([this, id] { on_outgoing_relay_ready(id); });
  relay->start();
}

void p2p_manager::on_outgoing_relay_ready(uint64_t id) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished) return;
  outgoing& entry = it->second;
  if (entry.delivered || entry.ice_completed) return;
  plog("relay ready for " + entry.target + ", delivering session");
  abort_lan(entry);
  entry.delivered = true;
  ready_fn ready = std::move(entry.ready);
  entry.ready = nullptr;
  if (ready) ready(entry.switcher);
}

void p2p_manager::handle_status(uint64_t id,
                                const signal_session_info& session) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished) return;
  outgoing& entry = it->second;
  if (!entry.agent) return;
  if (session.closed || session.expired) {
    finish_outgoing(id, "the ICE session was closed");
    return;
  }
  if (!entry.answer_applied && !session.answer.empty()) {
    plog("applying answer (" + std::to_string(session.to_candidates.size()) +
         " candidate(s))");
    entry.agent->apply_remote_offer(session.answer,
                                    session.to_candidates);
    entry.answer_applied = true;
  }
  if (entry.agent->state() == JUICE_STATE_COMPLETED) deliver_outgoing(id);
}

void p2p_manager::deliver_outgoing(uint64_t id) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end() || it->second.finished) return;
  outgoing& entry = it->second;
  if (entry.ice_completed || !entry.agent) return;
  entry.ice_completed = true;
  const std::string remote = entry.agent->selected_remote();
  plog(direct_path_line(remote));
  const auto endpoint = parse_endpoint(remote);
  auto ice = make_live_ice(entry.agent, endpoint.first, endpoint.second);

  if (entry.delivered && entry.switcher) {
    // The session is already live on the relay; move it to the direct path.
    plog("switching " + entry.target + " to p2p");
    entry.switcher->set_ice(ice);
    entry.ice = ice;
    entry.finished = true;
    {
      std::lock_guard<std::mutex> lock(outgoing_mutex_);
      outgoing_poll_.erase(id);
    }
    outgoing_.erase(it);
    return;
  }

  // The relay is not ready yet: use ICE directly and ignore a late relay.
  abort_lan(entry);
  entry.delivered = true;
  entry.ice = ice;
  entry.finished = true;
  ready_fn ready = std::move(entry.ready);
  {
    std::lock_guard<std::mutex> lock(outgoing_mutex_);
    outgoing_poll_.erase(id);
  }
  outgoing_.erase(it);
  if (ready) ready(ice);
}

void p2p_manager::finish_outgoing(uint64_t id, const std::string& error) {
  auto it = outgoing_.find(id);
  if (it == outgoing_.end()) return;
  outgoing& entry = it->second;
  if (entry.finished) {
    outgoing_.erase(it);
    return;
  }
  entry.finished = true;
  abort_lan(entry);
  if (entry.delivered) {
    // The proxy already owns a live relay session; an ICE failure must not
    // tear it down.
    if (entry.agent) entry.agent->close();
    {
      std::lock_guard<std::mutex> lock(outgoing_mutex_);
      outgoing_poll_.erase(id);
    }
    outgoing_.erase(it);
    return;
  }
  error_fn callback = std::move(entry.error);
  if (entry.agent) entry.agent->close();
  if (entry.relay) entry.relay->close(transport_close::normal, "connect failed");
  {
    std::lock_guard<std::mutex> lock(outgoing_mutex_);
    outgoing_poll_.erase(id);
  }
  outgoing_.erase(it);
  if (callback) callback(error);
}

void p2p_manager::start_incoming(const signal_session_info& session) {
  refresh_stun();
  if (incoming_.count(session.connect_id) != 0 ||
      completed_incoming_.count(session.connect_id) != 0) {
    return;
  }
  plog("incoming " + session.connect_id + " from " + session.from_name);
  incoming entry;
  entry.connect_id = session.connect_id;
  entry.created_ms = now_ms();
  // The relay-only initiator sends a placeholder SDP, not an ICE offer.
  // Do not let a failed ICE attempt erase this entry before the relay pairs.
  auto agent = session.offer == "v=0" ? nullptr : make_agent();
  entry.agent = agent;
  incoming_.emplace(session.connect_id, std::move(entry));

  // Open the relay in parallel with ICE; whichever path is ready first starts
  // the session, and the relay switches to ICE when the checks complete.
  enqueue([this, connect_id = session.connect_id] {
    server_client::relay_info info;
    std::string error;
    const uint64_t started_ms = now_ms();
    const bool created = server_->relay_create(connect_id, info, error);
    const uint64_t create_ms = now_ms() - started_ms;
    if (!created) {
      plog("incoming relay unavailable after " + std::to_string(create_ms) +
           " ms: " + error);
      return;
    }
    post_([this, connect_id, create_ms, info = std::move(info)]() mutable {
      start_relay_incoming(connect_id, std::move(info), create_ms);
    });
  });

  if (!agent) return;
  agent->set_handlers(
      [this, id = session.connect_id](const std::string& sdp) {
        auto it = incoming_.find(id);
        if (it != incoming_.end()) it->second.candidates.push_back(sdp);
      },
      [this, id = session.connect_id] {
        auto it = incoming_.find(id);
        if (it == incoming_.end() || it->second.answered) return;
        it->second.answered = true;
        const std::string answer = it->second.agent->local_description();
        const std::vector<std::string> candidates = it->second.candidates;
        enqueue([this, id, answer, candidates] {
          std::string error;
          if (!server_->signal_answer(id, answer, candidates, error)) {
            post_([this, id, error] { finish_incoming(id, error); });
          }
        });
      },
      [this, id = session.connect_id](int state) {
        if (state == JUICE_STATE_COMPLETED) {
          plog("incoming state completed");
          deliver_incoming(id);
        } else if (state == JUICE_STATE_FAILED) {
          plog("incoming ICE failed");
          finish_incoming(id, "ICE failed");
        }
      },
      nullptr);

  std::string error;
  if (!agent->start(stun_host_, stun_port_, error)) {
    finish_incoming(session.connect_id, error);
    return;
  }
  agent->apply_remote_offer(session.offer, session.from_candidates);
}

void p2p_manager::start_relay_incoming(const std::string& connect_id,
                                       server_client::relay_info info,
                                       uint64_t create_ms) {
  auto it = incoming_.find(connect_id);
  if (it == incoming_.end() || it->second.finished) return;
  it->second.relay_create_ms = create_ms;
  it->second.relay_started_ms = now_ms();
  plog("relay start incoming " + connect_id + " (create " +
       std::to_string(create_ms) + " ms)");
  auto relay = make_relay(info);
  auto switcher = std::make_shared<switchable_transport>(relay);
  it->second.relay = relay;
  it->second.switcher = switcher;
  relay->set_ready_handler(
      [this, connect_id] { on_incoming_relay_ready(connect_id); });
  relay->start();
}

void p2p_manager::on_incoming_relay_ready(const std::string& connect_id) {
  auto it = incoming_.find(connect_id);
  if (it == incoming_.end() || it->second.finished) return;
  incoming& entry = it->second;
  if (entry.relay_delivered) return;
  if (entry.ice_delivered) {
    if (entry.relay) entry.relay->close(transport_close::normal,
                                        "p2p already established");
    return;
  }
  const uint64_t now = now_ms();
  relay_timing timing;
  timing.create_ms = entry.relay_create_ms;
  timing.pair_ms = now > entry.relay_started_ms ? now - entry.relay_started_ms
                                                : 0;
  timing.total_ms = now > entry.created_ms ? now - entry.created_ms : 0;
  plog(relay_timing_line(connect_id, timing));
  plog("incoming " + connect_id + " relay ready, starting session");
  entry.relay_delivered = true;
  auto controller = std::make_shared<session_controller>(
      registry_, entry.switcher, options_);
  controller->start(nullptr);
}

void p2p_manager::deliver_incoming(const std::string& connect_id) {
  auto it = incoming_.find(connect_id);
  if (it == incoming_.end() || it->second.finished) return;
  incoming& entry = it->second;
  if (entry.ice_delivered) return;
  entry.ice_delivered = true;
  plog("incoming " + connect_id + " ICE completed");
  const std::string remote = entry.agent->selected_remote();
  plog("incoming " + connect_id + " " + direct_path_line(remote));
  const auto endpoint = parse_endpoint(remote);
  auto transport = make_live_ice(entry.agent, endpoint.first, endpoint.second);

  if (entry.relay_delivered && entry.switcher) {
    plog("incoming " + connect_id + " switching to p2p");
    entry.switcher->set_ice(transport);
    entry.finished = true;
    completed_incoming_.insert(connect_id);
    incoming_.erase(it);
    return;
  }

  entry.finished = true;
  completed_incoming_.insert(connect_id);
  incoming_.erase(it);
  auto controller =
      std::make_shared<session_controller>(registry_, transport, options_);
  controller->start(nullptr);
}

void p2p_manager::finish_incoming(const std::string& connect_id,
                                  const std::string& error) {
  (void)error;
  auto it = incoming_.find(connect_id);
  if (it == incoming_.end()) return;
  incoming& entry = it->second;
  entry.finished = true;
  if (entry.agent) entry.agent->close();
  if (entry.relay_delivered) {
    // The session already lives on the relay; do not close the relay/switcher.
    incoming_.erase(it);
    return;
  }
  if (entry.relay) entry.relay->close(transport_close::normal, "connect failed");
  completed_incoming_.insert(connect_id);
  incoming_.erase(it);
}

std::pair<std::string, unsigned int> p2p_manager::parse_endpoint(
    const std::string& endpoint) {
  // libjuice prints the selected pair as "host:port" with no brackets, so the
  // grammar in net/endpoint.cpp is what decides where the address ends and a
  // bare IPv6 address does not lose its last group to the port.
  net::endpoint parsed;
  if (!net::parse_endpoint(endpoint, parsed)) return {"p2p", 0};
  return {parsed.host, parsed.port};
}

}  // namespace molink
