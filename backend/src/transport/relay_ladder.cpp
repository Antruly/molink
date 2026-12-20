#include "transport/relay_ladder.h"

#include <cstdio>
#include <utility>

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>

#include "protocol/frame_packet.h"

namespace molink {
namespace {

/// The line grammar probes match on: `protocol=<quic|tcp|http3|ws>`.
/// Transports name themselves; websocket is the one alias the probes call ws.
std::string protocol_label(const relay_session* transport) {
  if (transport == nullptr) return "none";
  const std::string name = transport->name();
  if (name == "websocket") return "ws";
  return name.empty() ? "none" : name;
}

/// One token, so `reason=...` never swallows the rest of the line.
std::string short_reason(const std::string& reason) {
  std::string out;
  out.reserve(reason.size());
  for (const char ch : reason) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                    ch == '.' || ch == ':';
    out.push_back(ok ? ch : '_');
    if (out.size() >= 60) break;
  }
  return out.empty() ? "unknown" : out;
}

void stderr_sink(const std::string& line) {
  std::fprintf(stderr, "%s\n", line.c_str());
  std::fflush(stderr);
}

}  // namespace

relay_ladder::relay_ladder(uvcpp::uvcpp_loop* loop,
                           std::vector<factory> factories,
                           int attempt_timeout_ms,
                           log_sink log)
    : loop_(loop),
      factories_(std::move(factories)),
      attempt_timeout_ms_(attempt_timeout_ms),
      log_(std::move(log)) {
  if (!log_) log_ = stderr_sink;
  if (loop_ != nullptr) {
    timer_ = std::make_unique<uvcpp::uvcpp_timer>(loop_);
    timer_->init();
  }
}

relay_ladder::~relay_ladder() {
  destroying_ = true;
  close(transport_close::normal, "gone");
}

bool relay_ladder::is_open() const { return ready_ && !closed_; }

void relay_ladder::set_ready_handler(std::function<void()> ready) {
  ready_handler_ = std::move(ready);
  if (ready_ && !closed_ && ready_handler_) {
    std::function<void()> handler = ready_handler_;
    handler();
  }
}

void relay_ladder::set_progress_handler(std::function<void()> progress) {
  progress_handler_ = std::move(progress);
}

void relay_ladder::set_handlers(text_handler on_text,
                                binary_handler on_binary,
                                close_handler on_close) {
  text_ = std::move(on_text);
  binary_ = std::move(on_binary);
  on_close_ = std::move(on_close);
}

void relay_ladder::start() {
  if (started_) return;
  started_ = true;
  try_next();
}

void relay_ladder::try_next() {
  if (closed_) return;
  if (next_ >= factories_.size()) {
    log_("relay ladder exhausted tries=" + std::to_string(attempts_));
    deliver_close(transport_close::policy,
                  "all relay endpoints failed");
    return;
  }
  factory create = factories_[next_++];
  ++attempts_;
  const std::size_t attempt_number = attempts_;
  attempt_logged_fail_ = false;
  attempt_acknowledged_ = false;
  if (!create) {
    attempt_protocol_ = "none";
    log_attempt(attempt_protocol_, false, "no-factory");
    try_next();
    return;
  }
  active_ = create();
  if (!active_) {
    attempt_protocol_ = "none";
    log_attempt(attempt_protocol_, false, "no-transport");
    try_next();
    return;
  }
  attempt_protocol_ = protocol_label(active_.get());
  install_handlers();
  std::shared_ptr<relay_session> transport = active_;
  transport->set_ready_handler([this] { on_active_ready(); });
  relay_session* current = active_.get();
  transport->set_progress_handler([this, current] {
    if (active_.get() != current) return;
    on_active_progress();
  });
  transport->start();
  // The last endpoint has nowhere to fall back to: let it wait for its peer
  // instead of abandoning a slow but valid pairing. A transport that
  // acknowledges synchronously during start (UDP) has already armed the
  // longer pairing window; a synchronous failure may already have moved to
  // the next attempt.
  if (attempts_ == attempt_number && active_.get() == transport.get() &&
      !attempt_acknowledged_ && next_ < factories_.size()) {
    start_timer();
  }
}

void relay_ladder::install_handlers() {
  relay_session* current = active_.get();
  active_->set_handlers(
      [this](const std::string& text) {
        if (text_) text_(text);
      },
      [this](const uint8_t* data, std::size_t len) {
        if (binary_) binary_(data, len);
      },
      [this, current](int code, const std::string& reason) {
        // Ignore a late close from an attempt that was already abandoned.
        if (active_.get() != current) return;
        on_active_closed(code, reason);
      });
}

void relay_ladder::log_attempt(const std::string& protocol, bool ok,
                               const std::string& reason) {
  log_("relay attempt protocol=" + protocol + " result=" +
       (ok ? "ok" : "fail") + " reason=" + short_reason(reason));
}

void relay_ladder::on_active_ready() {
  if (closed_) return;
  stop_timer();
  ready_ = true;
  active_protocol_ = active_ ? active_->name() : "relay";
  log_attempt(protocol_label(active_.get()), true, "ready");
  if (ready_handler_) {
    std::function<void()> handler = ready_handler_;
    handler();
  }
}

void relay_ladder::on_active_progress() {
  if (closed_ || ready_ || !active_) return;
  if (attempt_acknowledged_) return;
  attempt_acknowledged_ = true;
  // Pairing is by session token: the relay endpoint already accepted this
  // side, so abandoning the attempt on the short connection timeout would
  // detach and erase the session before the other side joins. Wait for the
  // peer instead (45 s, refreshed from the acknowledgement).
  start_timer(kJoinWaitTimeoutMs);
  if (progress_handler_) {
    std::function<void()> handler = progress_handler_;
    handler();
  }
}

void relay_ladder::on_active_closed(int code, const std::string& reason) {
  if (closed_) return;
  if (ready_) {
    deliver_close(code, reason);
    return;
  }
  // A timeout closes the transport first and already logged this attempt;
  // the close callback must not report the same attempt twice.
  if (!attempt_logged_fail_) {
    log_attempt(attempt_protocol_, false, reason);
    attempt_logged_fail_ = true;
  }
  // Failed before pairing: keep the abandoned transport alive past this
  // callback. It is usually closed from inside its own data callback, so
  // dropping the last reference here would free its parser mid-read.
  std::shared_ptr<relay_session> failed = active_;
  active_.reset();
  stop_timer();
  retire(std::move(failed));
  try_next();
}

void relay_ladder::retire(std::shared_ptr<relay_session> transport) {
  if (!transport) return;
  retired_.push_back(std::move(transport));
  // Tests build a ladder without a loop: nothing can tick, so the transport
  // stays parked until the ladder itself goes away. Same while the destructor
  // runs — arming a timer there would only race its own teardown.
  if (loop_ == nullptr || destroying_) return;
  if (retire_timer_ == nullptr) {
    retire_timer_ = std::make_unique<uvcpp::uvcpp_timer>(loop_);
    retire_timer_->init();
  }
  // Zero delay: the next tick, which is after every frame callback on this
  // stack has returned.
  retire_timer_->start(
      [this](uvcpp::uvcpp_timer*) { retired_.clear(); }, 0, 0);
}

void relay_ladder::start_timer(int timeout_ms) {
  if (timer_ == nullptr || closed_ || ready_) return;
  timer_->stop();
  timer_->start(
      [this](uvcpp::uvcpp_timer*) {
        if (closed_ || ready_ || !active_) return;
        std::shared_ptr<relay_session> failed = active_;
        active_.reset();
        if (failed) {
          log_attempt(attempt_protocol_, false, "timeout");
          attempt_logged_fail_ = true;
          failed->close(transport_close::normal, "relay attempt timed out");
          retire(std::move(failed));
        }
        try_next();
      },
      static_cast<std::uint64_t>(timeout_ms > 0 ? timeout_ms
                                                : attempt_timeout_ms_),
      0);
}

void relay_ladder::stop_timer() {
  if (timer_ != nullptr) timer_->stop();
}

bool relay_ladder::send_text(const std::string& text) {
  // Legacy callers (the browser proxy forwards the page's messages through
  // this path) use the untyped API. Text on this protocol is always control,
  // so go through the channel overload: the leg applies its write window and
  // control accounting only there.
  return send_text(transport_channel::control, text);
}

bool relay_ladder::send_text(transport_channel channel,
                             const std::string& text) {
  if (!ready_ || closed_ || !active_) return false;
  return active_->send_text(channel, text);
}

bool relay_ladder::send_binary(const uint8_t* data, std::size_t len) {
  // Same for the legacy binary path: classify by MOLK packet header so the
  // bytes reach the leg on the channel whose write-window share they belong
  // to. Forwarding the untyped send instead let h2/h3 relay legs bypass
  // admission and lose the control ledger, as in 0.12.563.
  transport_channel channel = transport_channel::control;
  switch (protocol::packet_stream_of(data, len)) {
    case protocol::packet_stream::video:
      channel = transport_channel::video;
      break;
    case protocol::packet_stream::audio:
      channel = transport_channel::audio;
      break;
    case protocol::packet_stream::file:
      channel = transport_channel::file;
      break;
    case protocol::packet_stream::control:
      break;
  }
  return send_binary(channel, data, len);
}

bool relay_ladder::send_binary(transport_channel channel, const uint8_t* data,
                               std::size_t len) {
  // The ladder must not collapse the caller's channel: the underlying
  // h2/h3 relay legs apply their channel shares only on this overload, so
  // falling back to the untyped send would bypass the write window.
  if (!ready_ || closed_ || !active_) return false;
  return active_->send_binary(channel, data, len);
}

uint64_t relay_ladder::take_video_drops() {
  if (!active_) return 0;
  return active_->take_video_drops();
}

std::size_t relay_ladder::video_backlog_bytes() const {
  if (!active_) return 0;
  return active_->video_backlog_bytes();
}

std::size_t relay_ladder::control_backlog_bytes() const {
  if (!active_) return 0;
  return active_->control_backlog_bytes();
}

void relay_ladder::close(int code, const std::string& reason) {
  (void)code;
  (void)reason;
  if (closed_) return;
  closed_ = true;
  stop_timer();
  std::shared_ptr<relay_session> transport = active_;
  active_.reset();
  if (transport) {
    transport->close(transport_close::normal, "relay closed");
    // close() may be reached from inside that transport's data callback too.
    retire(std::move(transport));
  }
}

void relay_ladder::deliver_close(int code, const std::string& reason) {
  if (close_delivered_) return;
  close_delivered_ = true;
  closed_ = true;
  stop_timer();
  if (on_close_) {
    close_handler handler = std::move(on_close_);
    on_close_ = nullptr;
    handler(code, reason);
  }
}

}  // namespace molink
