// Settings round-trip for the host-side port-forward opt-in. The HTTP handler
// in api.cpp parses `port_forward_enabled` into auth_state's setter and reads
// it back through settings(), so exercising the setter plus the persisted
// file covers both directions of /api/settings for this field.
//
// It also pins the compiled host_only default: false in the full product, true
// when configured with -DMOLINK_HOST_ONLY_BUILD=ON, and always overridable by
// the persisted file after the host-only build has written it.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "auth_state.h"
#include "net/dial_settings.h"
#include "settings.h"
#include "settings_apply.h"
#include "util.h"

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

void set_config_dir(const fs::path& dir) {
#if defined(_WIN32)
  _putenv_s("MOLINK_CONFIG_DIR", dir.string().c_str());
#else
  setenv("MOLINK_CONFIG_DIR", dir.string().c_str(), 1);
#endif
}

fs::path make_temp_dir() {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = fs::temp_directory_path() /
                       ("molink-settings-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

std::string read_text(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

bool contains(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

void test_port_forward_flag_round_trips(const fs::path& dir) {
  const fs::path settings_path = dir / "settings";

  molink::app_settings seed;
  seed.device_name = "settings-test";
  seed.long_term_code = "Test1234";
  molink::save_settings(seed);

  // The core constructs auth_state from load_settings(); the API handler then
  // calls the same setter and reads settings() back for its JSON response.
  molink::auth_state auth(molink::load_settings());
  expect(!auth.settings().port_forward_enabled,
         "port forwarding is off by default");

  auth.set_port_forward_enabled(true);
  expect(auth.settings().port_forward_enabled,
         "the setter flips the value the GET response reads");
  expect(contains(read_text(settings_path), "port_forward_enabled=1\n"),
         "the settings file records port_forward_enabled=1");

  const molink::app_settings reloaded = molink::load_settings();
  expect(reloaded.port_forward_enabled,
         "true survives a save/load round trip");
  expect(reloaded.device_name == "settings-test",
         "unrelated settings survive the rewrite");

  auth.set_port_forward_enabled(false);
  expect(!auth.settings().port_forward_enabled,
         "the setter can turn it off again");
  expect(contains(read_text(settings_path), "port_forward_enabled=0\n"),
         "the settings file records port_forward_enabled=0");
  expect(!molink::load_settings().port_forward_enabled,
         "false survives a save/load round trip");
}

// The host_only default is compiled in: off for the full product, on for the
// host-only product. default_host_only() is the single source of truth, so the
// test asserts both the function and the struct's member initializer.
void test_host_only_default_source() {
  const fs::path dir = make_temp_dir();
  set_config_dir(dir);

  const molink::app_settings fresh;
  expect(fresh.host_only == molink::default_host_only(),
         "app_settings takes host_only from the compiled default");
#if defined(MOLINK_HOST_ONLY_BUILD) && MOLINK_HOST_ONLY_BUILD
  expect(molink::default_host_only(),
         "MOLINK_HOST_ONLY_BUILD=ON makes host_only default true");
#else
  expect(!molink::default_host_only(),
         "a normal build keeps host_only default false");
#endif
  expect(molink::load_settings().host_only == molink::default_host_only(),
         "a missing settings file keeps the compiled default");

  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A settings file can already contain host_only=0: written by the full product
// (the two products share %APPDATA%\moLink) or by a release that predates the
// host-only default. The host-only build must start in host-only mode anyway,
// then honour the user turning it off.
void test_host_only_upgrade_and_opt_out() {
  const fs::path dir = make_temp_dir();
  set_config_dir(dir);
  {
    std::ofstream out(dir / "settings", std::ios::binary | std::ios::trunc);
    out << "device_name=settings-test-upgrade\n";
    out << "host_only=0\n";
  }

  molink::app_settings loaded = molink::load_settings();
  if (molink::default_host_only()) {
    expect(loaded.host_only,
           "the host-only build overrides a pre-host-only host_only=0");
    // The first save records that this build owns the setting. After that, an
    // explicit off is the user's choice and survives a reload.
    loaded.host_only = false;
    molink::save_settings(loaded);
    expect(fs::exists(dir / "host_only_build"),
           "a host-only save records the ownership marker");
    expect(!molink::load_settings().host_only,
           "after the marker, the user's host_only=0 is honoured");
  } else {
    expect(!loaded.host_only, "the full build honours host_only=0");
    loaded.host_only = true;
    molink::save_settings(loaded);
    expect(molink::load_settings().host_only,
           "the full build honours host_only=1");
    expect(!fs::exists(dir / "host_only_build"),
           "the full build never writes the host-only marker");
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

// The storage root follows the same path as the other settings: the setter is
// what POST /api/settings calls, the file is what a restart reads, and an
// empty value means "platform default" rather than "write to a folder named ''".
void test_download_root_round_trips(const fs::path& dir) {
  set_config_dir(dir);
  const fs::path settings_path = dir / "settings";

  molink::app_settings seed;
  seed.device_name = "settings-test-storage";
  seed.long_term_code = "Test1234";
  molink::save_settings(seed);

  molink::auth_state auth(molink::load_settings());
  expect(auth.settings().download_root.empty(),
         "no stored root means the platform default");
  expect(molink::effective_download_root(auth.settings()) ==
             molink::effective_download_root(molink::app_settings{}),
         "an empty setting resolves to the compiled default");

  const std::string chosen =
      molink::path_to_utf8(dir / "存储 位置");
  auth.set_download_root(chosen);
  expect(auth.settings().download_root == chosen,
         "the setter flips the value the GET response reads");
  expect(contains(read_text(settings_path), "download_root=" + chosen + "\n"),
         "the settings file records download_root");
  expect(molink::load_settings().download_root == chosen,
         "the chosen root survives a save/load round trip");
  expect(molink::effective_download_root(molink::load_settings()) == chosen,
         "the effective root follows the stored value");

  auth.set_download_root(std::string());
  expect(molink::load_settings().download_root.empty(),
         "clearing the setting persists and restores the default");
}

// The directory's certificate check starts on and only the explicit setter
// (what POST /api/settings calls) turns it off. The value survives a restart,
// so a self-signed directory keeps working after the core restarts.
void test_server_insecure_tls_round_trips(const fs::path& dir) {
  const fs::path settings_path = dir / "settings";

  molink::app_settings seed;
  seed.device_name = "settings-test-insecure";
  seed.long_term_code = "Test1234";
  molink::save_settings(seed);

  molink::auth_state auth(molink::load_settings());
  expect(!auth.settings().server_insecure_tls,
         "server certificate verification is on by default");
  expect(contains(read_text(settings_path), "server_insecure_tls=0\n"),
         "the default is written explicitly");

  auth.set_server_insecure_tls(true);
  expect(auth.settings().server_insecure_tls,
         "the setter flips the value the GET response reads");
  expect(contains(read_text(settings_path), "server_insecure_tls=1\n"),
         "the settings file records server_insecure_tls");
  expect(molink::load_settings().server_insecure_tls,
         "the choice survives a save/load round trip");

  auth.set_server_insecure_tls(false);
  expect(!molink::load_settings().server_insecure_tls,
         "turning it back off persists too");
}

void test_one_setting_does_not_reset_another(const fs::path& dir) {  const fs::path settings_path = dir / "settings";

  molink::app_settings seed;
  seed.device_name = "settings-test-2";
  seed.long_term_code = "Test1234";
  molink::save_settings(seed);

  molink::auth_state auth(molink::load_settings());
  auth.set_terminal_enabled(true);
  auth.set_port_forward_enabled(true);

  const molink::app_settings reloaded = molink::load_settings();
  expect(reloaded.port_forward_enabled && reloaded.terminal_enabled,
         "port forwarding and the terminal opt-in coexist");
  expect(contains(read_text(settings_path), "port_forward_enabled=1\n"),
         "both flags are written to the same settings file");
  expect(contains(read_text(settings_path), "terminal_enabled=1\n"),
         "the terminal flag is not clobbered by the port-forward save");
}

// Address-family policy: old files without the two keys load as enabled/auto,
// the new keys round-trip, and an invalid preference is rejected without
// touching the persisted file.
void test_network_family_settings(const fs::path& dir) {
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  set_config_dir(dir);
  const fs::path settings_path = dir / "settings";
  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << "device_name=legacy-host\n";
    out << "stun_server=stun.example:3478\n";
    out << "advertise=192.168.2.112:28400\n";
    out << "custom_future_key=keep-me\n";
  }

  const molink::app_settings legacy = molink::load_settings();
  expect(legacy.net_ipv6_enabled,
         "an old settings file without net_ipv6_enabled defaults to enabled");
  expect(legacy.net_family_preference == "auto",
         "an old settings file without net_family_preference defaults to auto");
  expect(legacy.device_name == "legacy-host" &&
             legacy.stun_server == "stun.example:3478" &&
             legacy.advertise == "192.168.2.112:28400",
         "reading an old file keeps its other keys");

  molink::auth_state auth(legacy);
  const std::string saved = read_text(settings_path);
  expect(contains(saved, "net_ipv6_enabled=1\n"),
         "the defaults are written explicitly");
  expect(contains(saved, "net_family_preference=auto\n"),
         "the default preference is written explicitly");
  expect(contains(saved, "device_name=legacy-host\n") &&
             contains(saved, "advertise=192.168.2.112:28400\n"),
         "rewriting the file keeps unrelated keys");
  expect(contains(saved, "custom_future_key=keep-me\n"),
         "rewriting the file keeps keys this release does not know");

  expect(auth.set_network_settings(false, "ipv4"),
         "a valid network policy is accepted");
  expect(!auth.settings().net_ipv6_enabled &&
             auth.settings().net_family_preference == "ipv4",
         "the setter updates the values GET returns");
  expect(contains(read_text(settings_path), "net_ipv6_enabled=0\n"),
         "disabling IPv6 is persisted");
  expect(contains(read_text(settings_path), "net_family_preference=ipv4\n"),
         "the family preference is persisted");
  const molink::app_settings reloaded = molink::load_settings();
  expect(!reloaded.net_ipv6_enabled &&
             reloaded.net_family_preference == "ipv4",
         "the network policy survives a save/load round trip");

  const std::string before_bad = read_text(settings_path);
  expect(!auth.set_network_settings(true, "v5"),
         "an invalid family preference is rejected");
  expect(!auth.settings().net_ipv6_enabled &&
             auth.settings().net_family_preference == "ipv4",
         "a rejected change leaves the live settings alone");
  expect(read_text(settings_path) == before_bad,
         "a rejected change does not rewrite the settings file");

  molink::net::dial_family_preference parsed =
      molink::net::dial_family_preference::automatic;
  expect(molink::net::parse_dial_family_preference("v5", parsed) == false,
         "the strict parser rejects an unknown spelling");
  expect(molink::net::parse_dial_family_preference("auto", parsed) &&
             parsed == molink::net::dial_family_preference::automatic &&
             molink::net::parse_dial_family_preference("ipv6", parsed) &&
             parsed == molink::net::dial_family_preference::ipv6 &&
             molink::net::parse_dial_family_preference("ipv4", parsed) &&
             parsed == molink::net::dial_family_preference::ipv4,
         "the parser accepts exactly auto, ipv6 and ipv4");

  // A malformed value already in the file falls back to auto rather than
  // failing the load, and the other key still parses.
  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << "device_name=bad-pref\n";
    out << "net_ipv6_enabled=0\n";
    out << "net_family_preference=v5\n";
  }
  const molink::app_settings malformed = molink::load_settings();
  expect(!malformed.net_ipv6_enabled,
         "net_ipv6_enabled still loads when the sibling key is invalid");
  expect(malformed.net_family_preference == "auto",
         "an invalid stored preference falls back to auto");

  // Leave the process-global runtime policy at its default for other tests.
  molink::net::apply_dial_settings(true, "auto");
}


// The settings apply audit: every managed settings key has a classification,
// all three outcomes (a live, b applied on save, c restart required) are
// represented, and the restart-required list tracks changed keys against the
// boot snapshot.
void test_settings_apply_audit() {
  const auto& table = molink::settings_audit_table();
  expect(table.size() >= 50, "the audit table lists the managed settings");

  bool has_a = false;
  bool has_b = false;
  bool has_c = false;
  bool keys_unique = true;
  bool evidence_present = true;
  for (std::size_t i = 0; i < table.size(); ++i) {
    const molink::setting_audit_entry& entry = table[i];
    expect(entry.key != nullptr && entry.key[0] != '\0',
           "every audit row has a key");
    expect(entry.evidence != nullptr && entry.evidence[0] != '\0',
           "every audit row carries its evidence");
    if (entry.evidence == nullptr || entry.evidence[0] == '\0') {
      evidence_present = false;
    }
    if (entry.kind == molink::setting_apply_kind::a_immediate) has_a = true;
    if (entry.kind == molink::setting_apply_kind::b_apply_on_save) has_b = true;
    if (entry.kind == molink::setting_apply_kind::c_restart_required) has_c = true;
    for (std::size_t j = i + 1; j < table.size(); ++j) {
      if (std::string(entry.key) == table[j].key) keys_unique = false;
    }
  }
  expect(has_a && has_b && has_c,
         "the audit table covers a, b and c classifications");
  expect(keys_unique, "audit keys are unique");
  expect(evidence_present, "audit rows cite their code path");

  const molink::setting_audit_entry* remote =
      molink::find_setting_audit("allow_remote_access");
  expect(remote != nullptr &&
             remote->kind == molink::setting_apply_kind::a_immediate,
         "allow_remote_access is classified as already immediate");
  const molink::setting_audit_entry* cursor =
      molink::find_setting_audit("show_remote_cursor");
  expect(cursor != nullptr &&
             cursor->kind == molink::setting_apply_kind::b_apply_on_save,
         "show_remote_cursor is applied to capture on save");
  const molink::setting_audit_entry* terminal =
      molink::find_setting_audit("terminal_enabled");
  expect(terminal != nullptr &&
             terminal->kind == molink::setting_apply_kind::b_apply_on_save,
         "terminal_enabled closes live terminals on save");
  const molink::setting_audit_entry* encrypt_lan =
      molink::find_setting_audit("encrypt_lan");
  expect(encrypt_lan != nullptr &&
             encrypt_lan->kind == molink::setting_apply_kind::c_restart_required,
         "encrypt_lan requires a restart");
  expect(molink::setting_needs_restart("encrypt_remote"),
         "encrypt_remote requires a restart");
  expect(!molink::setting_needs_restart("audio_quality"),
         "audio_quality does not require a restart");

  // Pending restart keys compare the stored value with the boot snapshot.
  molink::app_settings boot;
  expect(molink::pending_restart_keys(boot, boot).empty(),
         "an unchanged configuration needs no restart");
  molink::app_settings changed = boot;
  changed.encrypt_lan = !boot.encrypt_lan;
  const std::vector<std::string> pending =
      molink::pending_restart_keys(changed, boot);
  expect(pending.size() == 1 && pending.front() == "encrypt_lan",
         "changing encrypt_lan lists only that key as pending");

  const fs::path dir = make_temp_dir();
  set_config_dir(dir);
  molink::app_settings seed;
  seed.device_name = "settings-test-restart";
  seed.long_term_code = "Test1234";
  molink::save_settings(seed);
  molink::auth_state auth(molink::load_settings());
  expect(auth.restart_required_keys().empty(),
         "a freshly booted auth_state has no pending restart keys");
  auth.set_transport_security(auth.settings().encrypt_remote,
                              !auth.settings().encrypt_lan);
  const std::vector<std::string> keys = auth.restart_required_keys();
  expect(keys.size() == 1 && keys.front() == "encrypt_lan",
         "auth_state reports encrypt_lan changed since boot");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_session_close_on_lan_disable() {
  expect(!molink::session_closed_on_lan_disable("quic", "quic"),
         "a QUIC session with no peer address survives a settings save");
  expect(!molink::session_closed_on_lan_disable("127.0.0.1", "websocket"),
         "a loopback WebSocket session survives a settings save");
  expect(!molink::session_closed_on_lan_disable("::1", "websocket"),
         "an IPv6 loopback session survives a settings save");
  expect(!molink::session_closed_on_lan_disable("", "websocket"),
         "an empty peer address is not treated as a LAN peer");
  expect(molink::session_closed_on_lan_disable("192.168.1.20", "websocket"),
         "a LAN WebSocket session is closed when remote access is off");
  expect(molink::session_closed_on_lan_disable("192.168.1.20", "quic"),
         "a QUIC session that does carry a LAN address is closed");
}

}  // namespace

int main() {
  const fs::path dir = make_temp_dir();
  set_config_dir(dir);
  test_port_forward_flag_round_trips(dir);
  test_download_root_round_trips(dir);
  test_server_insecure_tls_round_trips(dir);
  test_one_setting_does_not_reset_another(dir);
  test_host_only_default_source();
  test_host_only_upgrade_and_opt_out();
  test_network_family_settings(dir);
  test_settings_apply_audit();
  test_session_close_on_lan_disable();
  std::error_code ec;
  fs::remove_all(dir, ec);
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
