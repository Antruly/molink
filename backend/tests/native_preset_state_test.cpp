// Viewer preset state shared with the Windows shell: the six-tier table,
// full-field wire payloads, 120/300 ms debouncing, last-sent de-duplication,
// the observed applied receipt and per-host:port storage.
#include <cstdio>
#include <string>

#include "preset_message.h"
#include "preset_state.h"

namespace {

using namespace molink::preset;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq(const std::string& actual, const std::string& expected,
               const char* description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %s\n  actual:   %s\n",
               description, expected.c_str(), actual.c_str());
}

void test_plan_table_matches_web() {
  struct row {
    const char* name;
    const char* mode;
    int fps;
    int min_fps;
    int max_fps;
    int qp;
    int bitrate;
    const char* rate_mode;
    const char* format;
    const char* chroma;
  };
  const row expected[plan_count] = {
      {"turbo", "turbo", 10, 5, 15, 0, 2500, "auto", "preset", "gray"},
      {"smooth", "smooth", 24, 8, 30, 0, 6000, "auto", "preset", "420"},
      {"balanced", "balanced", 30, 10, 30, 0, 0, "auto", "preset", "420"},
      {"hd", "quality", 45, 15, 60, 0, 0, "auto", "preset", "420"},
      {"truecolor", "lossless", 18, 10, 20, 0, 0, "cq", "bgra", "444"},
      {"auto", "balanced", 30, 5, 30, 0, 0, "auto", "preset", "auto"},
  };
  const preset_plan* list = plans();
  expect(plan_count == 6, "exactly six tiers");
  for (std::size_t i = 0; i < plan_count; ++i) {
    const preset_plan& plan = list[i];
    const row& want = expected[i];
    expect(std::string(plan.name) == want.name && plan.fps == want.fps &&
               plan.min_fps == want.min_fps && plan.max_fps == want.max_fps &&
               plan.qp == want.qp && plan.bitrate_kbps == want.bitrate &&
               std::string(plan.mode) == want.mode &&
               std::string(plan.rate_mode) == want.rate_mode &&
               std::string(plan.format) == want.format &&
               std::string(plan.chroma) == want.chroma,
           "tier fields match the Web PRESET_PLANS");
  }
  expect(default_preset() == preset_id::smooth, "default tier is smooth");
  expect(preset_index_of(preset_id::hd) == 3 &&
             preset_index_of(preset_id::smooth) == 1,
         "preset ids map to Web order indexes");
}

void test_full_field_serialization() {
  expect_eq(
      preset_message_json(preset_id::truecolor, 0),
      R"({"type":"session-preset","preset":"truecolor","fps":18,"quality":0,"bitrate_kbps":0,"rate_mode":"cq","format":"bgra","chroma":"444","codec":"auto"})",
      "fixed payload carries every wire field");

  advanced_params params;
  params.fps = 20;
  params.quality = 40;
  params.bitrate_kbps = 8000;
  params.rate_mode = "cbr";
  params.format = "rgb24";
  params.chroma = "444";
  params.codec = "vp9";
  expect_eq(
      advanced_preset_message_json(params),
      R"({"type":"session-preset","preset":"custom","fps":20,"quality":40,"bitrate_kbps":8000,"rate_mode":"cbr","format":"preset","chroma":"420","codec":"vp9"})",
      "custom payload sends all fields with the explicit-codec 4:2:0 rule");

  params.codec = "auto";
  expect_eq(
      advanced_preset_message_json(params),
      R"({"type":"session-preset","preset":"custom","fps":20,"quality":40,"bitrate_kbps":8000,"rate_mode":"cbr","format":"rgb24","chroma":"444","codec":"auto"})",
      "custom 4:4:4 keeps the RGB24 format");
}

void test_debounce_and_dedup() {
  change_pump pump;
  const std::string a = preset_message_json(preset_id::balanced, 30);
  const std::string b = preset_message_json(preset_id::hd, 45);
  const std::string c = preset_message_json(preset_id::truecolor, 18);

  // Fixed tiers wait 120 ms and only the final message is sent.
  expect(pump.schedule(a, kFixedDebounceMs, 1000),
         "a new fixed payload is scheduled");
  std::string sent;
  expect(!pump.take_due(1119, &sent), "fixed payload is not due before 120 ms");
  expect(pump.take_due(1120, &sent) && sent == a,
         "fixed payload is due at 120 ms");
  expect(!pump.has_pending(), "the pump is empty after taking the payload");
  pump.mark_sent(a);
  expect(!pump.schedule(a, kFixedDebounceMs, 1200),
         "the exact last-sent payload is de-duplicated");

  // A slider drag reschedules the 300 ms deadline; only the last value goes.
  expect(pump.schedule(b, kAdvancedDebounceMs, 2000),
         "advanced B is scheduled");
  expect(pump.schedule(c, kAdvancedDebounceMs, 2100),
         "advanced C replaces B");
  expect(!pump.take_due(2399, &sent),
         "advanced payload is not due before the debounce");
  expect(pump.take_due(2400, &sent) && sent == c,
         "only the last advanced payload is sent");
  pump.mark_sent(c);

  // Moving back to the value already on the host cancels the timer.
  pump.mark_sent(a);
  expect(pump.schedule(b, kAdvancedDebounceMs, 3000),
         "a new value is scheduled");
  expect(!pump.schedule(a, kAdvancedDebounceMs, 3100),
         "returning to the last-sent value is dropped");
  expect(!pump.has_pending(), "the pending timer is cancelled");
  expect(!pump.take_due(4000, &sent),
         "a cancelled payload is never sent");

  // The same pending value does not move its deadline.
  expect(pump.schedule(b, kAdvancedDebounceMs, 5000),
         "B is scheduled again");
  expect(pump.schedule(b, kAdvancedDebounceMs, 5200),
         "the same pending value is accepted");
  expect(pump.take_due(5300, &sent) && sent == b,
         "a repeated update keeps the original 300 ms deadline");

  // A failed send can be retried without counting as a repeat.
  pump.retry(sent, 120, 5400);
  expect(!pump.take_due(5519, &sent), "a retry waits its delay");
  expect(pump.take_due(5520, &sent) && sent == b, "the retry is delivered");
}

void test_applied_receipt_merge() {
  applied_reply parsed;
  expect(parse_session_preset_reply(
             R"({"type":"session-preset","applied":true,"preset":"balanced","actual":{"fps":30,"quality":"balanced","format":"bgra","chroma":"420","codec":"vp9"}})",
             &parsed),
         "a session-preset reply parses");
  expect(parsed.applied && parsed.preset == "balanced" &&
             parsed.actual.fps == 30 && parsed.actual.quality == "balanced" &&
             parsed.actual.format == "bgra" &&
             parsed.actual.chroma == "420" && parsed.actual.codec == "vp9",
         "every applied actual field is parsed");

  applied_reply state;
  expect(merge_applied_reply(&state, parsed),
         "applied:true merges into the observed state");
  expect(state.applied && state.preset == "balanced" &&
             state.actual.fps == 30 && state.actual.codec == "vp9",
         "the merged state carries the actual line");

  applied_reply rejected;
  expect(parse_session_preset_reply(
             R"({"type":"session-preset","applied":false,"preset":"hd","actual":{"fps":1}})",
             &rejected),
         "an applied:false reply parses");
  expect(!merge_applied_reply(&state, rejected),
         "applied:false is not an observation");
  expect(state.preset == "balanced" && state.actual.fps == 30 &&
             state.actual.codec == "vp9",
         "applied:false leaves the previous actual line untouched");

  // The retired quality acknowledgement still parses as an observation.
  applied_reply legacy;
  expect(parse_quality_reply(
             R"({"type":"quality","mode":"smooth","format":"rgb565","fps":24})",
             &legacy) &&
             merge_applied_reply(&state, legacy),
         "a legacy quality reply merges");
  expect(state.actual.fps == 24 && state.actual.format == "rgb565" &&
             state.actual.chroma == "565" && state.actual.codec.empty(),
         "the legacy reply feeds the actual line");
}

void test_per_host_storage() {
  expect_eq(preset_storage_key(" 10.0.0.5 ", 28418),
            "molink.preset.10.0.0.5:28418",
            "preset storage key matches the Web prefix and trims the host");
  expect_eq(advanced_storage_key("host", 1234),
            "molink.advanced.host:1234",
            "advanced storage key matches the Web prefix");
  expect_eq(std::string(kDefaultPresetStorageKey), "molink.defaultPreset",
            "default preset key matches the Web");

  stored_preset saved;
  saved.preset = preset_id::hd;
  saved.has_fps = true;
  saved.fps = 22;
  saved.custom = true;
  saved.updated_at = 1700000000123LL;
  const std::string raw = serialize_stored_preset(saved);
  expect_eq(raw,
            R"({"preset":"hd","fps":22,"custom":true,"updatedAt":1700000000123})",
            "stored preset serializes with Web field names");
  stored_preset loaded;
  expect(parse_stored_preset(raw, &loaded), "stored preset round-trips");
  expect(loaded.preset == preset_id::hd && loaded.has_fps && loaded.fps == 22 &&
             loaded.custom && loaded.updated_at == 1700000000123LL,
         "every stored preset field round-trips");

  expect(parse_stored_preset(R"({"preset":"quality","fps":90})", &loaded),
         "a legacy stored tier parses");
  expect(loaded.preset == preset_id::hd && loaded.has_fps &&
             loaded.fps == 60 && !loaded.custom,
         "legacy tiers migrate and fps clamps to 60");
  expect(parse_stored_preset("{}", &loaded) &&
             loaded.preset == preset_id::smooth && !loaded.has_fps,
         "an empty object falls back to smooth without fps");
  expect(!parse_stored_preset("not json", &loaded),
         "malformed stored preset JSON is rejected");

  advanced_params fallback = default_advanced_params(preset_id::smooth);
  advanced_params parsed;
  expect(parse_advanced_params(
             R"({"fps":90,"quality":-2,"bitrate_kbps":99999,"rate_mode":"vbr","format":"rgb24","chroma":"444","codec":"vp9"})",
             fallback, &parsed),
         "stored advanced params parse");
  expect(parsed.fps == 60 && parsed.quality == 0 &&
             parsed.bitrate_kbps == 50000 && parsed.rate_mode == "auto" &&
             parsed.format == "rgb24" && parsed.chroma == "444" &&
             parsed.codec == "vp9",
         "advanced bounds clamp and unknown enums fall back per field");

  expect(parse_advanced_params(R"({"fps":20})", fallback, &parsed) &&
             parsed.fps == 20 && parsed.bitrate_kbps == fallback.bitrate_kbps &&
             parsed.chroma == fallback.chroma && parsed.codec == "auto",
         "missing advanced fields keep the fallback");
  expect(!parse_advanced_params("[]", fallback, &parsed),
         "non-object advanced storage is rejected");

  const std::string advanced_raw = serialize_advanced_params(parsed);
  advanced_params round;
  expect(parse_advanced_params(advanced_raw, fallback, &round) &&
             round.fps == 20 &&
             round.bitrate_kbps == fallback.bitrate_kbps,
         "advanced storage round-trips");
}

}  // namespace

int main() {
  test_plan_table_matches_web();
  test_full_field_serialization();
  test_debounce_and_dedup();
  test_applied_receipt_merge();
  test_per_host_storage();
  std::printf("native_preset_state: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
