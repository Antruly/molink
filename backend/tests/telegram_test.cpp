// Telegram access-request alerts: the configuration rules, the message and
// payload text, Bot API answer parsing, and the exactly-once tracker. No
// socket and no Bot API are involved, so this runs wherever the core builds.
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "notify/telegram_rules.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

std::map<std::string, std::string> g_test_env;

const char* test_env(const char* name) {
  const auto it = g_test_env.find(name);
  return it == g_test_env.end() ? nullptr : it->second.c_str();
}

molink::notify::telegram_config config_from(
    const std::map<std::string, std::string>& values) {
  g_test_env = values;
  return molink::notify::parse_telegram_config(test_env);
}

void test_config_defaults() {
  const auto config = config_from({});
  expect(config.token.empty(), "no token means no token");
  expect(config.chat_id.empty(), "no chat id means no chat id");
  expect(config.api_base == "https://api.telegram.org",
         "the Bot API base defaults to api.telegram.org");
  expect(config.access_requests,
         "the default event subscription is the access request");
  expect(!molink::notify::telegram_usable(config),
         "a token-less configuration is not usable");
}

void test_config_full() {
  const auto config = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "  123456:AAE-secret  "},
      {"MOLINK_TELEGRAM_CHAT_ID", "424242"},
      {"MOLINK_TELEGRAM_API_BASE", "http://127.0.0.1:8081/"},
      {"MOLINK_TELEGRAM_EVENTS", "access_request"},
  });
  expect(config.token == "123456:AAE-secret", "the token is trimmed");
  expect(config.chat_id == "424242", "the chat id is kept as text");
  expect(config.api_base == "http://127.0.0.1:8081",
         "a trailing slash is removed from the base");
  expect(config.access_requests, "access_request is subscribed");
  expect(molink::notify::telegram_usable(config),
         "token + chat id + one event is usable");
}

void test_config_gates() {
  expect(!molink::notify::telegram_usable(config_from({
             {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
         })),
         "a token without a chat id sends nothing");
  expect(!molink::notify::telegram_usable(config_from({
             {"MOLINK_TELEGRAM_CHAT_ID", "42"},
         })),
         "a chat id without a token sends nothing");
  expect(!molink::notify::telegram_usable(config_from({
             {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
             {"MOLINK_TELEGRAM_CHAT_ID", "42"},
             {"MOLINK_TELEGRAM_EVENTS", "session"},
         })),
         "an unknown event name does not count as a subscription");
  expect(molink::notify::telegram_usable(config_from({
             {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
             {"MOLINK_TELEGRAM_CHAT_ID", "42"},
             {"MOLINK_TELEGRAM_EVENTS", " alerts , access_request "},
         })),
         "unknown names are skipped and the known one still subscribes");
}

void test_mask() {
  expect(molink::notify::mask_bot_token("123456:AAE-secret") ==
             "123456:***",
         "the bot id stays readable and the secret half is masked");
  expect(molink::notify::mask_bot_token("no-colon") == "***",
         "a malformed token leaks nothing");
}

void test_url() {
  const auto config = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "123456:AAE"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_API_BASE", "http://127.0.0.1:9"},
  });
  expect(molink::notify::send_message_url(config) ==
             "http://127.0.0.1:9/bot123456:AAE/sendMessage",
         "the sendMessage URL is base + bot<token> + /sendMessage");

  auto broken = config;
  broken.api_base = "ftp://example";
  expect(molink::notify::send_message_url(broken).empty(),
         "a non-http base yields no URL instead of a bad request");
}

void test_text() {
  const std::string text = molink::notify::access_request_text(
      "书房主机", "探针手机", "192.168.2.50", "probe-client");
  expect(contains(text, "书房主机"), "the host name is in the text");
  expect(contains(text, "探针手机"), "the requesting name is in the text");
  expect(contains(text, "192.168.2.50"), "the peer address is in the text");
  expect(contains(text, "probe-client"), "the client name is in the text");
  expect(contains(text, "批准"), "the text tells the user what to do");

  const std::string fallback =
      molink::notify::access_request_text("", "", "", "");
  expect(contains(fallback, "这台电脑"), "an unnamed host has a fallback");
  expect(!contains(fallback, "：\n"), "no field is left visibly empty");
}

void test_payload() {
  const std::string payload = molink::notify::send_message_payload(
      "424242", "quote \" backslash \\ newline \n tab \t");
  expect(contains(payload, "\"chat_id\":\"424242\""),
         "the chat id is a JSON string");
  expect(contains(payload, R"(quote \")"),
         "quotes in the text are escaped");
  expect(contains(payload, R"(backslash \\ newline)"),
         "backslashes in the text are escaped");
  expect(contains(payload, R"(newline \n tab)"),
         "newlines in the text are escaped");
  expect(contains(payload, R"(tab \t)"), "tabs in the text are escaped");
  expect(contains(payload, "\"link_preview_options\""),
         "the payload disables the link preview");
}

void test_outcome() {
  auto out = molink::notify::parse_send_outcome(
      200, R"({"ok":true,"result":{"message_id":7}})");
  expect(out.ok && out.status == 200, "ok:true on 200 is success");

  out = molink::notify::parse_send_outcome(
      400, R"({"ok":false,"description":"Bad Request: chat not found"})");
  expect(!out.ok, "ok:false is a failure");
  expect(contains(out.error, "chat not found"),
         "Telegram's description is carried through");

  out = molink::notify::parse_send_outcome(200, R"({"ok":false,"error_code":403,
      "description":"bot was blocked by the user"})");
  expect(!out.ok && contains(out.error, "blocked"),
         "a 200 with ok:false still fails");

  out = molink::notify::parse_send_outcome(502, "<html>bad gateway</html>");
  expect(!out.ok && contains(out.error, "502"),
         "a proxy page is reported as an invalid response with its status");

  out = molink::notify::parse_send_outcome(200, "");
  expect(!out.ok && contains(out.error, "empty"),
         "an empty body is a failure, not a silent success");
}

void test_tracker_delivers_once() {
  molink::notify::alert_tracker tracker;
  const std::vector<uint32_t> pending{7};
  auto tick = tracker.poll(pending, 1000);
  expect(tick.due.size() == 1 && tick.due[0] == 7,
         "a new request is due on the first tick");

  tracker.delivered(7);
  tick = tracker.poll(pending, 2000);
  expect(tick.due.empty(), "a delivered request is not sent again");
  expect(tick.abandoned.empty(), "a delivered request is not abandoned");

  tick = tracker.poll({}, 3000);
  expect(tracker.tracked() == 0, "an answered request is forgotten");
}

void test_tracker_retries() {
  molink::notify::alert_tracker tracker;
  const std::vector<uint32_t> pending{9};
  auto tick = tracker.poll(pending, 0);
  expect(tick.due.size() == 1, "first attempt is due");

  tracker.failed(9, 0);
  tick = tracker.poll(pending, 100);
  expect(tick.due.empty(), "a failed request waits out the retry delay");

  tick = tracker.poll(pending, molink::notify::alert_tracker::kRetryDelayMs);
  expect(tick.due.size() == 1, "the retry is due after the delay");

  tracker.failed(9, molink::notify::alert_tracker::kRetryDelayMs);
  tick = tracker.poll(pending,
                      molink::notify::alert_tracker::kRetryDelayMs * 3);
  expect(tick.due.size() == 1, "the second retry is due after its delay");
  tracker.failed(9, molink::notify::alert_tracker::kRetryDelayMs * 3);
  tick = tracker.poll(pending,
                      molink::notify::alert_tracker::kRetryDelayMs * 6);
  expect(tick.due.empty(), "no attempt is left after the cap");
  expect(tick.abandoned.size() == 1 && tick.abandoned[0] == 9,
         "the abandoned id is reported once its last attempt failed");

  tick = tracker.poll(pending,
                      molink::notify::alert_tracker::kRetryDelayMs * 7);
  expect(tick.abandoned.empty(), "the abandoned id is not reported again");

  tick = tracker.poll({}, 0);
  expect(tracker.tracked() == 0, "the abandoned entry is forgotten");
}

}  // namespace

int main() {
  test_config_defaults();
  test_config_full();
  test_config_gates();
  test_mask();
  test_url();
  test_text();
  test_payload();
  test_outcome();
  test_tracker_delivers_once();
  test_tracker_retries();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
