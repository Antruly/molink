// Telegram access-request alerts: the configuration rules, the message and
// payload text, Bot API answer parsing, and the exactly-once tracker. No
// socket and no Bot API are involved, so this runs wherever the core builds.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "notify/session_events.h"
#include "notify/telegram_rules.h"
#include "notify/telegram_store.h"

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

void test_alert_config() {
  auto only = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_EVENTS", "alert"},
  });
  expect(only.alerts && !only.access_requests && !only.session_events,
         "alert alone is recognised as a subscription");
  expect(molink::notify::telegram_startable(only),
         "alert alone can start the notifier");
  expect(molink::notify::telegram_usable(only),
         "alert alone is a usable destination");
  const auto plural = config_from({
      {"MOLINK_TELEGRAM_BOT_TOKEN", "1:x"},
      {"MOLINK_TELEGRAM_CHAT_ID", "42"},
      {"MOLINK_TELEGRAM_EVENTS", "access_request, alerts"},
  });
  expect(plural.alerts && plural.access_requests,
         "the plural spelling is accepted beside another event");
  const std::string text = molink::notify::port_busy_alert_text("书房主机", 28418);
  expect(contains(text, "「书房主机」启动失败"),
         "the port alert names the machine and the failure");
  expect(contains(text, "28418"), "the port alert carries the port number");
  expect(contains(text, "已被占用"), "the port alert says the port is taken");
  expect(contains(molink::notify::port_busy_alert_text("", 40701),
                  "「这台电脑」启动失败"),
         "an unnamed host still produces a readable port alert");
  const std::string stopped = molink::notify::host_stopped_alert_text(
      "书房主机", "收到停止信号 SIGTERM (15)");
  expect(contains(stopped, "「书房主机」服务已停止"),
         "the shutdown alert names the machine and the stop");
  expect(contains(stopped, "收到停止信号 SIGTERM (15)"),
         "the shutdown alert carries the stop reason");
  expect(contains(molink::notify::host_stopped_alert_text("", ""),
                  "「这台电脑」服务已停止"),
         "an unnamed host still produces a readable shutdown alert");
  expect(contains(molink::notify::host_stopped_alert_text("主机", ""),
                  "正常关闭"),
         "an empty reason falls back to a normal shutdown");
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

void test_approval_keyboard() {
  using action = molink::notify::telegram_command::action;
  const std::string nonce = "a1b2c3d4e5f60718";
  const std::string allow =
      molink::notify::approval_callback_data(action::approve, 12, nonce);
  const std::string deny =
      molink::notify::approval_callback_data(action::deny, 12, nonce);
  expect(allow == "ap|12|" + nonce, "the allow token names its request");
  expect(deny == "dn|12|" + nonce, "the deny token names its request");
  expect(allow.size() <= 64, "callback_data stays under Telegram's 64 bytes");
  expect(molink::notify::approval_callback_data(action::none, 12, nonce).empty(),
         "an unknown action produces no token");
  expect(molink::notify::approval_callback_data(action::approve, 0, nonce).empty(),
         "request ids start at 1");
  expect(molink::notify::approval_callback_data(action::approve, 12, "short").empty(),
         "a malformed nonce is refused, not embedded");

  const std::string markup = molink::notify::approval_keyboard(nonce, 12);
  expect(contains(markup, "\"inline_keyboard\""),
         "the keyboard is an inline keyboard");
  expect(contains(markup, "\"text\":\"允许\"") &&
             contains(markup, "\"text\":\"拒绝\""),
         "both answers are offered");
  expect(contains(markup, allow) && contains(markup, deny),
         "the buttons carry the one-shot tokens");

  const std::string with =
      molink::notify::send_message_payload("424242", "hi", markup);
  expect(contains(with, "\"reply_markup\":{\"inline_keyboard\""),
         "a markup is attached to the message");
  const std::string without = molink::notify::send_message_payload("424242", "hi");
  expect(!contains(without, "reply_markup"),
         "a plain message carries no keyboard");
}

void test_parse_approval_callback() {
  using action = molink::notify::telegram_command::action;
  auto cb = molink::notify::parse_approval_callback("dn|7|a1b2c3d4e5f60718");
  expect(cb.act == action::deny && cb.id == 7 &&
             cb.nonce == "a1b2c3d4e5f60718",
         "a deny token round-trips");
  cb = molink::notify::parse_approval_callback("ap|4294967295|a1b2c3d4e5f60718");
  expect(cb.act == action::approve && cb.id == 4294967295u,
         "the largest request id parses");
  expect(molink::notify::parse_approval_callback("ap|0|a1b2c3d4e5f60718").act ==
             action::none,
         "id 0 is not a request");
  expect(molink::notify::parse_approval_callback("ap|7|A1B2C3D4E5F60718").act ==
             action::none,
         "uppercase hex is not what the host minted");
  expect(molink::notify::parse_approval_callback("ap|7|a1b2c3d4e5f6071").act ==
             action::none,
         "a truncated nonce is refused");
  expect(molink::notify::parse_approval_callback("xx|7|a1b2c3d4e5f60718").act ==
             action::none,
         "an unknown verb is refused");
  expect(molink::notify::parse_approval_callback("ap|7x|a1b2c3d4e5f60718").act ==
             action::none,
         "a trailing character in the id is refused");
  expect(molink::notify::parse_approval_callback("/approve 7").act ==
             action::none,
         "typed text is not a button token");
}

void test_parse_callback_updates() {
  const std::string body = R"({"ok":true,"result":[
    {"update_id":20,"callback_query":{"id":"q1","data":"ap|3|a1b2c3d4e5f60718",
      "message":{"message_id":55,"date":1700000000,"chat":{"id":424242}}}},
    {"update_id":21,"callback_query":{"id":"q2","data":"ap|4|a1b2c3d4e5f60718",
      "message":{"message_id":56,"date":1700000000,"chat":{"id":999}}}},
    {"update_id":22,"callback_query":{"id":"q3","data":"ap|5|zzzz",
      "message":{"message_id":57,"date":1700000000,"chat":{"id":424242}}}},
    {"update_id":23,"callback_query":{"id":"q4","data":"dn|6|a1b2c3d4e5f60718",
      "from":{"id":424242}}}
  ]})";
  const auto batch =
      molink::notify::parse_updates(200, body, "424242", 1699990000);
  expect(batch.ok, "a getUpdates answer with button presses parses");
  expect(batch.callbacks.size() == 2,
         "only presses from the bound chat with a host token are returned");
  expect(batch.callbacks[0].act ==
                 molink::notify::telegram_command::action::approve &&
             batch.callbacks[0].id == 3 && batch.callbacks[0].query_id == "q1" &&
             batch.callbacks[0].message_id == 55,
         "the press carries its query, request and message ids");
  expect(batch.callbacks[1].act ==
                 molink::notify::telegram_command::action::deny &&
             batch.callbacks[1].id == 6,
         "the sender id is used when the update omits the message");
  expect(batch.ignored == 2,
         "another chat and a malformed token are counted, never run");
  expect(batch.next_offset == 24, "button press updates advance the offset");

  const auto allow = molink::notify::answer_callback_payload(
      "q1", "已允许连接请求 #3。", false);
  expect(contains(allow, "\"callback_query_id\":\"q1\"") &&
             contains(allow, "已允许") &&
             contains(allow, "\"show_alert\":false"),
         "the callback answer identifies the press and its result");
  const auto expired =
      molink::notify::answer_callback_payload("q2", "已过期", true);
  expect(contains(expired, "\"show_alert\":true"),
         "a late answer is shown as a modal");
  const auto clear = molink::notify::clear_keyboard_payload("424242", 55);
  expect(contains(clear, "\"message_id\":55") &&
             contains(clear, "\"inline_keyboard\":[]"),
         "the decided message loses its keyboard");
  expect(molink::notify::clear_keyboard_payload("424242", 0).empty(),
         "a message without an id is not edited");
}

void test_approval_tickets() {
  using outcome = molink::notify::approval_tickets::outcome;
  molink::notify::approval_tickets tickets;
  const std::string nonce = "0123456789abcdef";
  int64_t message = 0;
  expect(tickets.redeem(5, nonce, 1000, message) == outcome::unknown,
         "a press without a delivered alert is unknown");
  tickets.issue(5, nonce, 77, 1000);
  expect(tickets.redeem(5, "fedcba9876543210", 1001, message) ==
                 outcome::unknown &&
             tickets.size() == 1,
         "a wrong token does not burn the live one");
  expect(tickets.redeem(5, nonce, 1001, message) == outcome::accepted &&
             message == 77 && tickets.size() == 0,
         "the matching token is consumed and names its message");
  expect(tickets.redeem(5, nonce, 1002, message) == outcome::unknown,
         "a second press of the same button is unknown");

  tickets.issue(6, nonce, 88, 1000);
  expect(tickets.redeem(6, nonce,
                        1000 + molink::notify::approval_tickets::kLifetimeMs,
                        message) == outcome::accepted,
         "a ticket is still valid at the lifetime boundary");
  tickets.issue(7, nonce, 99, 1000);
  expect(tickets.redeem(7, nonce,
                        1001 + molink::notify::approval_tickets::kLifetimeMs,
                        message) == outcome::expired &&
             tickets.size() == 0,
         "an old ticket expires instead of approving a later request");

  tickets.issue(8, nonce, 100, 1000);
  tickets.issue(9, nonce, 101, 1000);
  tickets.forget({9});
  expect(tickets.size() == 1 &&
             tickets.redeem(8, nonce, 1100, message) == outcome::unknown,
         "an answered request's ticket is forgotten");
  expect(tickets.redeem(9, nonce, 1100, message) == outcome::accepted,
         "a still-pending request keeps its ticket");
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
  expect(out.message_id == 7,
         "the sent message id is kept so its keyboard can be removed");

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

void test_parse_bind_command() {
  expect(molink::notify::parse_bind_command("/bind 123456") == "123456",
         "a /bind with six digits carries the code");
  expect(molink::notify::parse_bind_command("  /BIND 000007\n") == "000007",
         "the verb is case-insensitive and leading zeros survive");
  expect(molink::notify::parse_bind_command("/bind@molink_bot 424242") ==
             "424242",
         "the client's @botname suffix is stripped");
  expect(molink::notify::parse_bind_command("/bind 12345").empty(),
         "a five-digit code is not the code the host printed");
  expect(molink::notify::parse_bind_command("/bind 1234567").empty(),
         "a seven-digit code is not the code the host printed");
  expect(molink::notify::parse_bind_command("/bind abcdef").empty(),
         "letters are not a code");
  expect(molink::notify::parse_bind_command("/bind").empty(),
         "a bind without a code does nothing");
  expect(molink::notify::parse_bind_command("bind 123456").empty(),
         "free text is not a command");
  expect(molink::notify::parse_bind_command("/approve 123456").empty(),
         "another command with six digits is not a bind");
}

void test_scan_bind_updates() {
  // Update 1 binds from a private chat; 2 is the same code typed into a group;
  // 3 is stale (queued before the host started); 4 is an unrelated message;
  // 5 is a button press.
  const std::string body = R"({"ok":true,"result":[
    {"update_id":101,"message":{"message_id":1,"date":1700000100,
      "text":"/bind 123456","chat":{"id":777,"type":"private"}}},
    {"update_id":102,"message":{"message_id":2,"date":1700000101,
      "text":"/bind 123456","chat":{"id":-100,"type":"group"}}},
    {"update_id":103,"message":{"message_id":3,"date":1700000001,
      "text":"/bind 123456","chat":{"id":888,"type":"private"}}},
    {"update_id":104,"message":{"message_id":4,"date":1700000102,
      "text":"hello","chat":{"id":999,"type":"private"}}},
    {"update_id":105,"callback_query":{"id":"cb","data":"ap|3|0123456789abcdef",
      "message":{"message_id":5,"date":1700000103,
        "chat":{"id":777,"type":"private"}}}}
  ]})";
  const molink::notify::bind_scan scan =
      molink::notify::scan_bind_updates(200, body, 1700000050);
  expect(scan.ok, "a Bot API answer is parsed");
  expect(scan.next_offset == 106, "the offset is one past the last update");
  expect(scan.requests.size() == 1, "only the private, fresh message binds");
  if (scan.requests.size() == 1) {
    expect(scan.requests[0].chat_id == "777", "the private chat id is carried");
    expect(scan.requests[0].code == "123456", "the code is carried");
  }
  expect(scan.ignored == 4, "group, stale, free text and callback are counted");

  const molink::notify::bind_scan rejected =
      molink::notify::scan_bind_updates(401, R"({"ok":false})", 0);
  expect(!rejected.ok && contains(rejected.error, "http status 401"),
         "a rejected getUpdates is reported, not treated as empty");

  const molink::notify::bind_scan garbage =
      molink::notify::scan_bind_updates(200, "<html>", 0);
  expect(!garbage.ok && !garbage.error.empty(),
         "a proxy answer is reported as invalid, not thrown");
}

void test_bound_chat_store() {
  namespace fs = std::filesystem;
  const fs::path dir =
      fs::temp_directory_path() / "molink-telegram-store-test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);

  expect(molink::notify::load_bound_chat(dir.string()).empty(),
         "no file means no saved chat");
  std::string error;
  expect(molink::notify::save_bound_chat(dir.string(), "424242", error),
         "a chat id is saved");
  expect(error.empty(), "a successful save clears the error");
  expect(molink::notify::load_bound_chat(dir.string()) == "424242",
         "the saved chat id is read back");

#if !defined(_WIN32)
  struct stat info {};
  const std::string path = molink::notify::bound_chat_path(dir.string());
  expect(::stat(path.c_str(), &info) == 0 &&
             (info.st_mode & 0777) == 0600,
         "the saved file is owner-only");
#endif

  error.clear();
  expect(!molink::notify::save_bound_chat(dir.string(), "not-a-chat", error),
         "a value that is not a chat id is refused");
  expect(!error.empty(), "the refusal explains itself");

  {
    std::ofstream raw(molink::notify::bound_chat_path(dir.string()),
                      std::ios::trunc);
    raw << "  -1001234567 \n";
  }
  expect(molink::notify::load_bound_chat(dir.string()) == "-1001234567",
         "surrounding whitespace is trimmed on read");

  fs::remove_all(dir, ec);
}

}  // namespace

int main() {
  test_config_defaults();
  test_config_full();
  test_config_gates();
  test_session_event_config();
  test_alert_config();
  test_session_event_text();
  test_session_event_queue();
  test_session_event_gate();
  test_mask();
  test_url();
  test_text();
  test_parse_command();
  test_parse_bind_command();
  test_scan_bind_updates();
  test_bound_chat_store();
  test_parse_updates();
  test_approval_keyboard();
  test_parse_approval_callback();
  test_parse_callback_updates();
  test_approval_tickets();
  test_payload();
  test_outcome();
  test_tracker_delivers_once();
  test_tracker_retries();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
