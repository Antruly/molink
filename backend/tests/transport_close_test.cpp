// The session close path. Closing a switchable_transport must close its relay
// and its ICE path and drop the references in the same call: a closed object
// that is still referenced keeps its socket and its relay pairing alive, and a
// reconnect right after a disconnect can land on that old session.

#include <cstdio>
#include <memory>
#include <string>

#include "transport/switchable_transport.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const char* what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

using namespace molink;

class fake_transport final : public session_transport {
 public:
  explicit fake_transport(std::string label) : label_(std::move(label)) {}

  const char* name() const override { return label_.c_str(); }
  std::string peer_ip() const override { return label_; }
  unsigned int peer_port() const override { return 0; }
  bool is_open() const override { return open_; }
  bool send_text(const std::string&) override { return open_; }
  bool send_binary(const uint8_t*, std::size_t) override { return open_; }
  void close(int, const std::string&) override {
    ++closes;
    open_ = false;
  }
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override {
    text_ = std::move(on_text);
    binary_ = std::move(on_binary);
    close_ = std::move(on_close);
  }

  /// The peer side of the link went away.
  void receive_close() {
    open_ = false;
    if (close_) close_(1001, "link closed");
  }

  int closes = 0;

 private:
  std::string label_;
  bool open_ = true;
  text_handler text_;
  binary_handler binary_;
  close_handler close_;
};

void test_local_close_releases_relay_and_ice() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);
  int closes = 0;
  switcher->set_handlers(
      {}, {}, [&closes](int, const std::string&) { ++closes; });
  switcher->set_ice(ice);

  switcher->close(1000, "viewer closed");
  expect(relay->closes == 1, "closing the session closes the relay once");
  expect(ice->closes == 1, "closing the session closes the ICE path once");
  expect(switcher->relay() == nullptr && switcher->ice() == nullptr,
         "closing the session releases both references");
  expect(!switcher->is_open(), "the session reports closed");
  expect(closes == 0, "a local close does not re-enter the session handler");

  switcher->close(1000, "again");
  expect(relay->closes == 1 && ice->closes == 1,
         "a second close releases nothing twice");
}

void test_peer_close_releases_relay_and_ice() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);
  int closes = 0;
  switcher->set_handlers(
      {}, {}, [&closes](int, const std::string&) { ++closes; });
  switcher->set_ice(ice);

  // ICE is the active path after the switch; the peer ending it must end the
  // session and take the relay down with it.
  ice->receive_close();
  expect(closes == 1, "a peer close reaches the session handler exactly once");
  expect(relay->closes == 1 && ice->closes == 1,
         "a peer close closes the relay and the ICE path once each");
  expect(switcher->relay() == nullptr && switcher->ice() == nullptr,
         "a peer close drops both references");

  // Before the switch the relay is the active path and its close ends the
  // session the same way.
  auto early_relay = std::make_shared<fake_transport>("relay");
  auto early = std::make_shared<switchable_transport>(early_relay);
  int early_closes = 0;
  early->set_handlers(
      {}, {}, [&early_closes](int, const std::string&) { ++early_closes; });
  early_relay->receive_close();
  expect(early_closes == 1 && early_relay->closes == 1,
         "a relay close before the switch ends the session once");
  expect(early->relay() == nullptr, "the released relay is forgotten");
}

}  // namespace

int main() {
  test_local_close_releases_relay_and_ice();
  test_peer_close_releases_relay_and_ice();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
