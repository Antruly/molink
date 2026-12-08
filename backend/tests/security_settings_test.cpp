// The idle lock (W3) used to be verifiable only by watching the UI. These
// checks pin the pieces behind GET/PUT /api/settings/security:
//
//   * the default document the route serializes (field names and types);
//   * a write that survives a save/load round trip, i.e. the same value the GET
//     would answer after a restart;
//   * the PUT gate refusing a request that carries no credential, and the
//     status the route answers in that case;
//   * the field validation the route reports as 400.
//
// The HTTP glue itself is three lines in api.cpp: gate -> parse -> apply, so
// exercising the functions it calls covers the route without a loopback
// listener.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "config.h"
#include "identity.h"
#include "lock_state.h"
#include "security_settings.h"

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
                       ("molink-security-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

// The response the GET route builds. Pinning the exact fields keeps a rename
// from silently breaking the acceptance script.
void test_default_document_serializes() {
  const molink::core_config fresh;
  expect(fresh.lock_timeout_seconds == molink::kDefaultIdleLockSeconds,
         "core_config starts at the compiled idle-lock default");
  expect(molink::kDefaultIdleLockSeconds == 60,
         "the compiled default is 60 seconds (W3)");

  const int seconds = molink::resolve_idle_lock_seconds(
      fresh.lock_timeout_seconds, fresh.lock_timeout_explicit, -1);
  expect(seconds == 60, "no flag and no file resolves to 60 s");
  const std::string source = molink::security_settings_source(
      fresh.lock_timeout_explicit, -1, seconds);
  expect(source == "default", "an unset timeout reports source=default");

  const molink::security_settings_view view =
      molink::read_security_settings(seconds, source);
  const uvcpp::uvcpp_json j = molink::security_settings_json(view);
  expect(j.size() == 3, "the document has exactly three fields");
  expect(j.contains("idle_lock_seconds") && j["idle_lock_seconds"].is_number(),
         "idle_lock_seconds is a number");
  expect(j["idle_lock_seconds"].get<int>() == 60,
         "idle_lock_seconds serializes as 60");
  expect(j.contains("lock_on_idle") && j["lock_on_idle"].is_boolean(),
         "lock_on_idle is a boolean");
  expect(j["lock_on_idle"].get<bool>(), "a 60 s timeout means lock_on_idle");
  expect(j["source"].is_string() && j["source"].get<std::string>() == "default",
         "source serializes as the string \"default\"");
}

// Source precedence: an explicit --lock-timeout wins over the persisted file,
// which wins over the compiled default. The route reports which one applied.
void test_source_precedence() {
  expect(molink::resolve_idle_lock_seconds(90, true, 300) == 90,
         "--lock-timeout wins over the persisted file");
  expect(molink::security_settings_source(true, 300, 90) == "command_line",
         "an explicit flag over a different file reports source=command_line");
  expect(molink::security_settings_source(true, 90, 90) == "user",
         "a write that made the file match the live value reports source=user");
  expect(molink::resolve_idle_lock_seconds(60, false, 300) == 300,
         "the persisted file wins over the compiled default");
  expect(molink::security_settings_source(false, 300, 300) == "user",
         "a persisted file reports source=user");
  expect(molink::security_settings_source(false, -1, 60) == "default",
         "a missing file reports source=default");
  expect(molink::resolve_idle_lock_seconds(60, false, -1) == 60,
         "a missing file falls back to the compiled default");
}

// A written value is what the next request reads: the live lock, the persisted
// file, and a fresh resolve after a restart agree.
void test_write_round_trips(const fs::path& dir) {
  set_config_dir(dir);
  std::error_code ec;
  fs::remove(fs::path(dir) / "lock_timeout", ec);

  molink::lock_state lock(molink::kDefaultIdleLockSeconds);
  const auto parsed =
      molink::parse_security_settings_update(R"({"idle_lock_seconds":120})");
  expect(parsed.status == molink::security_update_status::ok,
         "a single-field body parses");
  expect(parsed.update.has_idle_lock_seconds &&
             parsed.update.idle_lock_seconds == 120,
         "the parsed value is 120");

  int seconds = lock.timeout_seconds();
  std::string error;
  expect(molink::apply_security_settings_update(parsed.update, seconds, seconds,
                                                error),
         "the update applies");
  lock.set_timeout_seconds(seconds);
  molink::save_lock_timeout_setting(seconds);

  expect(lock.timeout_seconds() == 120, "the live lock reads back 120");
  expect(molink::load_lock_timeout_setting(-1) == 120,
         "the persisted file reads back 120");
  const molink::security_settings_view view = molink::read_security_settings(
      molink::resolve_idle_lock_seconds(molink::kDefaultIdleLockSeconds, false,
                                        molink::load_lock_timeout_setting(-1)),
      molink::security_settings_source(false,
                                          molink::load_lock_timeout_setting(-1),
                                          lock.timeout_seconds()));
  const uvcpp::uvcpp_json j = molink::security_settings_json(view);
  expect(j["idle_lock_seconds"].get<int>() == 120,
         "a later GET serializes the written value");
  expect(j["lock_on_idle"].get<bool>(), "120 s still means lock_on_idle");
  expect(j["source"].get<std::string>() == "user",
         "the written value reports source=user");

  // lock_on_idle alone turns the lock off / back to the default.
  const auto off = molink::parse_security_settings_update(R"({"lock_on_idle":false})");
  expect(off.status == molink::security_update_status::ok,
         "the boolean alone parses");
  int next = 120;
  expect(molink::apply_security_settings_update(off.update, next, next, error) &&
             next == 0,
         "lock_on_idle=false means 0 seconds (never)");
  const auto on = molink::parse_security_settings_update(R"({"lock_on_idle":true})");
  next = 0;
  expect(molink::apply_security_settings_update(on.update, next, next, error) &&
             next == molink::kDefaultIdleLockSeconds,
         "lock_on_idle=true from off restores the default");
  molink::save_lock_timeout_setting(0);
  expect(molink::load_lock_timeout_setting(-1) == 0,
         "0 persists and means never");
  expect(!molink::read_security_settings(0, "user").lock_on_idle,
         "0 seconds serializes lock_on_idle=false");
}

// The write gate: no credential is refused even on loopback; a session token
// works from either peer; the client token only works on loopback.
void test_write_requires_a_token() {
  using molink::security_write_gate;
  const security_write_gate bare = molink::check_security_write(false, false, false);
  expect(bare == security_write_gate::unauthorized,
         "a write with no credential is refused");
  expect(molink::security_write_http_status(bare) == 401,
         "the refusal is 401");
  expect(molink::check_security_write(true, false, false) ==
             security_write_gate::unauthorized,
         "a loopback write with no credential is refused too");
  expect(molink::check_security_write(true, true, false) ==
             security_write_gate::allowed,
         "the shell's client token may write on loopback");
  expect(molink::check_security_write(false, true, false) ==
             security_write_gate::unauthorized,
         "the client token is not accepted from a remote peer");
  expect(molink::check_security_write(false, false, true) ==
             security_write_gate::allowed,
         "a session token may write from a remote peer");
  expect(molink::security_write_http_status(security_write_gate::allowed) == 200,
         "an allowed write answers 200");
}

// Bad bodies are rejected with a code the route can put in its 400 body.
void test_invalid_bodies_are_rejected() {
  using molink::security_update_status;
  auto status_of = [](const char* body) {
    return molink::parse_security_settings_update(body).status;
  };
  expect(status_of("not json") == security_update_status::invalid_json,
         "a non-JSON body is rejected");
  expect(status_of("[]") == security_update_status::not_object,
         "a non-object body is rejected");
  expect(status_of(R"({"idle_lock_seconds":-1})") ==
             security_update_status::invalid_idle_lock_seconds,
         "a negative timeout is rejected");
  expect(status_of(R"({"idle_lock_seconds":86401})") ==
             security_update_status::invalid_idle_lock_seconds,
         "a timeout past a day is rejected");
  expect(status_of(R"({"idle_lock_seconds":12.5})") ==
             security_update_status::invalid_idle_lock_seconds,
         "a fractional timeout is rejected");
  expect(status_of(R"({"lock_on_idle":"yes"})") ==
             security_update_status::invalid_lock_on_idle,
         "a non-boolean lock_on_idle is rejected");
  expect(status_of(R"({"idle_lock":60})") ==
             security_update_status::unknown_field,
         "an unknown field is rejected rather than ignored");
  expect(status_of("{}") == security_update_status::ok,
         "an empty object changes nothing and is accepted");
  expect(status_of("") == security_update_status::ok,
         "an empty body is accepted as a no-op");
  expect(status_of(R"({"idle_lock_seconds":45,"lock_on_idle":false})") ==
             security_update_status::ok,
         "the fields parse together");

  molink::security_settings_update conflict;
  conflict.has_idle_lock_seconds = true;
  conflict.idle_lock_seconds = 45;
  conflict.has_lock_on_idle = true;
  conflict.lock_on_idle = false;
  int seconds = 60;
  std::string error;
  expect(!molink::apply_security_settings_update(conflict, seconds, seconds,
                                                 error) &&
             !error.empty(),
         "lock_on_idle=false with a non-zero timeout is a conflict");
  expect(seconds == 60, "a rejected update leaves the value alone");
}

}  // namespace

int main() {
  const fs::path dir = make_temp_dir();
  set_config_dir(dir);
  test_default_document_serializes();
  test_source_precedence();
  test_write_round_trips(dir);
  test_write_requires_a_token();
  test_invalid_bodies_are_rejected();
  std::error_code ec;
  fs::remove_all(dir, ec);
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
