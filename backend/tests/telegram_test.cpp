// Telegram access-request alerts: the configuration rules, the message and
// payload text, Bot API answer parsing, and the exactly-once tracker. No
// socket and no Bot API are involved, so this runs wherever the core builds.
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "notify/session_events.h"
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

void test_session_event_config() {
  auto both = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_EVENTS", "access_request, session_event"},
  });
  expect(both.access_requests && both.session_events,
         "a comma list subscribes to both event types");

  auto only = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_EVENTS", "session-event"},
  });
  expect(only.session_events && !only.access_requests,
         "session-event alone is recognised");
  expect(molink::notify::telegram_usable(only),
         "session events alone can start the notifier");

  const auto alias = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_EVENTS", "SESSION_EVENTS"},
  });
  expect(alias.session_events, "the plural spelling and case are accepted");
}

void test_session_event_text() {
  molink::notify::session_event closed;
  closed.type = molink::notify::session_event::kind::closed;
  closed.peer_ip = "192.168.2.50";
  closed.client = "办公室电脑";
  closed.reason = "peer closed (1000)";
  closed.duration_ms = 192000;  // 3 min 12 s
  const std::string text = molink::notify::session_event_text("书房主机", closed);
  expect(contains(text, "「书房主机」"), "the host name is in the close text");
  expect(contains(text, "会话已断开"), "the close text says what happened");
  expect(contains(text, "192.168.2.50"), "the peer address is in the close text");
  expect(contains(text, "办公室电脑"), "the viewer name is in the close text");
  expect(contains(text, "时长：3 分 12 秒"),
         "the duration is human readable");
  expect(contains(text, "peer closed (1000)"),
         "the close reason is carried through");

  closed.duration_ms = 900;
  expect(contains(molink::notify::session_event_text("", closed),
                  "时长：不到 1 秒"),
         "a sub-second session does not print 0 秒");

  molink::notify::session_event failed;
  failed.type = molink::notify::session_event::kind::auth_failed;
  failed.peer_ip = "::ffff:127.0.0.1";
  failed.client = "探针";
  failed.reason = "totp";
  const std::string failed_text =
      molink::notify::session_event_text("", failed);
  expect(contains(failed_text, "「这台电脑」"),
         "an unnamed host has a fallback in event text");
  expect(contains(failed_text, "登录尝试失败"),
         "the failure text says what happened");
  expect(contains(failed_text, "方式：两步验证码"),
         "the second factor is named, not printed as a raw field");
  failed.reason = "resume";
  expect(contains(molink::notify::session_event_text("", failed),
                  "方式：会话令牌"),
         "a rejected session token is named");
  failed.reason = "code";
  expect(contains(molink::notify::session_event_text("", failed),
                  "方式：验证码"),
         "a rejected code is named");
}

void test_session_event_queue() {
  molink::notify::session_event_queue queue;
  for (int i = 0; i < 40; ++i) {
    molink::notify::session_event event;
    event.peer_ip = std::to_string(i);
    queue.publish(event);
  }
  expect(queue.size() == molink::notify::session_event_queue::kMaxPending,
         "the queue is bounded");
  expect(queue.dropped() == 8, "the oldest events are the ones dropped");
  const auto first = queue.take(4);
  expect(first.size() == 4 && first.front().peer_ip == "8" &&
             first.back().peer_ip == "11",
         "take() returns the oldest surviving events");
  const auto rest = queue.take(1000);
  expect(rest.size() == 28 && queue.size() == 0,
         "take() drains at most what was asked and never more");
}

void test_session_event_gate() {
  molink::notify::session_event_gate gate;
  molink::notify::session_event closed;
  closed.type = molink::notify::session_event::kind::closed;
  closed.duration_ms = molink::notify::session_event_gate::kMinClosedMs - 1;
  expect(!gate.allow(closed, 0), "a probe-length session is not reported");
  closed.duration_ms = molink::notify::session_event_gate::kMinClosedMs;
  expect(gate.allow(closed, 0), "a real visit is reported");

  molink::notify::session_event failed;
  failed.type = molink::notify::session_event::kind::auth_failed;
  failed.peer_ip = "192.168.2.50";
  expect(gate.allow(failed, 1000), "the first failed sign-in is reported");
  expect(!gate.allow(failed, 2000),
         "a retry from the same address inside the cooldown is dropped");
  expect(gate.allow(failed, 61000),
         "the cooldown expires after a minute");
  failed.peer_ip = "192.168.2.51";
  expect(gate.allow(failed, 61500),
         "another address has its own cooldown");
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
  expect(molink::notify::bot_api_url(config, "getUpdates") ==
             "http://127.0.0.1:9/bot123456:AAE/getUpdates",
         "any Bot API method shares the base + bot<token> prefix");
  expect(molink::notify::bot_api_url(config, "").empty(),
         "an empty method yields no URL");
}

void test_text() {
  const std::string text = molink::notify::access_request_text(
      "书房主机", "探针手机", "192.168.2.50", "probe-client", 3);
  expect(contains(text, "书房主机"), "the host name is in the text");
  expect(contains(text, "探针手机"), "the requesting name is in the text");
  expect(contains(text, "192.168.2.50"), "the peer address is in the text");
  expect(contains(text, "probe-client"), "the client name is in the text");
  expect(contains(text, "编号：3"), "the request id is in the text");
  expect(contains(text, "/approve 3"), "the approve command is spelled out");
  expect(contains(text, "/deny 3"), "the deny command is spelled out");

  const std::string fallback =
      molink::notify::access_request_text("", "", "", "", 0);
  expect(contains(fallback, "这台电脑"), "an unnamed host has a fallback");
  expect(!contains(fallback, "：\n"), "no field is left visibly empty");
}

void test_parse_command() {
  using action = molink::notify::telegram_command::action;
  auto cmd = molink::notify::parse_command("/approve 3");
  expect(cmd.act == action::approve && cmd.id == 3,
         "a plain approve command names its request");
  cmd = molink::notify::parse_command("  /deny 42\n");
  expect(cmd.act == action::deny && cmd.id == 42,
         "surrounding whitespace is ignored");
  cmd = molink::notify::parse_command("/approve@molink_bot 7");
  expect(cmd.act == action::approve && cmd.id == 7,
         "the client's @botname suffix is stripped");
  cmd = molink::notify::parse_command("/APPROVE 9");
  expect(cmd.act == action::approve && cmd.id == 9,
         "the verb is case-insensitive");
  cmd = molink::notify::parse_command("/approve");
  expect(cmd.act == action::none, "a command without an id does nothing");
  cmd = molink::notify::parse_command("/approve 0");
  expect(cmd.act == action::none, "request ids start at 1");
  cmd = molink::notify::parse_command("/approve 3x");
  expect(cmd.act == action::none, "a trailing character is not a number");
  cmd = molink::notify::parse_command("/approve -1");
  expect(cmd.act == action::none, "a negative id does nothing");
  cmd = molink::notify::parse_command("please approve 3");
  expect(cmd.act == action::none, "free text is not a command");
  cmd = molink::notify::parse_command("/start");
  expect(cmd.act == action::none, "an unrelated command is ignored");
}

void test_parse_updates() {
  const std::string body = R"({"ok":true,"result":[
    {"update_id":10,"message":{"message_id":1,"date":1700000000,
      "chat":{"id":424242},"text":"/approve 3"}},
    {"update_id":11,"message":{"message_id":2,"date":1700000000,
      "chat":{"id":999},"text":"/approve 4"}},
    {"update_id":12,"message":{"message_id":3,"date":1700000000,
      "chat":{"id":424242},"text":"hello"}},
    {"update_id":13,"message":{"message_id":4,"date":1600000000,
      "chat":{"id":424242},"text":"/approve 5"}},
    {"update_id":14,"edited_message":{"date":1700000000}},
    {"update_id":15,"message":{"message_id":5,"date":1700000000,
      "chat":{"id":"424242"},"text":"/deny 6"}}
  ]})";
  const auto batch = molink::notify::parse_updates(200, body, "424242",
                                                   1699990000);
  expect(batch.ok, "a well-formed getUpdates answer parses");
  expect(batch.commands.size() == 2,
         "only commands from the bound chat are returned");
  expect(batch.commands[0].act ==
             molink::notify::telegram_command::action::approve &&
         batch.commands[0].id == 3,
         "the approve command is carried through");
  expect(batch.commands[1].act ==
             molink::notify::telegram_command::action::deny &&
         batch.commands[1].id == 6,
         "a string chat id is compared as text");
  expect(batch.next_offset == 16, "the next offset is the highest id + 1");
  expect(batch.ignored == 4,
         "other chats, free text, old backlog and non-message updates are counted");

  const auto error = molink::notify::parse_updates(
      401, R"({"ok":false,"error_code":401,"description":"Unauthorized"})",
      "424242", 0);
  expect(!error.ok && contains(error.error, "Unauthorized"),
         "a refused getUpdates carries Telegram's reason");
  expect(!molink::notify::parse_updates(200, "<html>", "424242", 0).ok,
         "a non-JSON answer is not silent success");
  const auto empty = molink::notify::parse_updates(
      200, R"({"ok":true,"result":[]})", "424242", 0);
  expect(empty.ok && empty.commands.empty() && empty.next_offset == 0,
         "an empty batch keeps the offset unchanged");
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
  test_session_event_config();
  test_session_event_text();
  test_session_event_queue();
  test_session_event_gate();
  test_mask();
  test_url();
  test_text();
  test_parse_command();
  test_parse_updates();
  test_payload();
  test_outcome();
  test_tracker_delivers_once();
  test_tracker_retries();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
