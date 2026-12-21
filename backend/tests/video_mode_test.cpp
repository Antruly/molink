#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "video_mode.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

bool contains(const std::vector<std::string>& values, const char* wanted) {
  return std::find(values.begin(), values.end(), wanted) != values.end();
}

/// Records the forced-mode calls the supervisor makes on the real capture.
struct fake_capture {
  int stream_always_calls = 0;
  bool last_stream_always = false;
  bool last_stream_locked = false;
  bool last_stream_fallback = false;
  int last_enter_percent = -1;
  bool av1_allowed = false;
  bool h264_allowed = false;
  bool vp9_allowed = false;
  bool vp8_allowed = false;
  int request_stream_calls = 0;

  void set_stream_always(bool always) {
    ++stream_always_calls;
    last_stream_always = always;
  }
  void set_stream_locked(bool locked) { last_stream_locked = locked; }
  void set_stream_fallback(bool allowed) { last_stream_fallback = allowed; }
  void set_stream_enter_percent(int percent) {
    last_enter_percent = percent;
  }
  void set_av1_stream_allowed(bool allowed) { av1_allowed = allowed; }
  void set_h264_stream_allowed(bool allowed) { h264_allowed = allowed; }
  void set_vp9_stream_allowed(bool allowed) { vp9_allowed = allowed; }
  void set_vp8_stream_allowed(bool allowed) { vp8_allowed = allowed; }
  void request_stream(uint64_t) { ++request_stream_calls; }
};

void test_settings_values_normalise() {
  using molink::normalize_video_mode;
  expect(normalize_video_mode("auto") == "auto", "auto stays auto");
  expect(normalize_video_mode("mixed") == "auto",
         "the legacy mixed spelling loads as auto");
  expect(normalize_video_mode("garbage") == "auto",
         "an unknown value falls back to auto");
  expect(normalize_video_mode("") == "auto",
         "an empty value falls back to auto");
  expect(normalize_video_mode("stream") == "stream",
         "stream stays a pinned stream");
  expect(normalize_video_mode("tiles") == "tiles",
         "tiles stays a pinned tile path");
}

void test_welcome_advertises_both_paths_in_auto() {
  using molink::advertised_stream_codecs;
  using molink::stream_codec_capabilities;
  stream_codec_capabilities host;
  host.av1 = host.vp9 = host.vp8 = host.h264 = true;
  const stream_codec_capabilities viewer = host;

  const std::vector<std::string> auto_codecs =
      advertised_stream_codecs("auto", host, viewer);
  expect(contains(auto_codecs, "tiles"),
         "auto advertises the tile fallback");
  expect(contains(auto_codecs, "av1") || contains(auto_codecs, "vp9") ||
             contains(auto_codecs, "vp8") ||
             contains(auto_codecs, "h264"),
         "auto advertises at least one stream encoder");
  expect(contains(auto_codecs, "av1"),
         "auto advertises every codec both sides support");
  expect(auto_codecs.back() == "tiles",
         "tiles is advertised after the stream codecs");

  const std::vector<std::string> tile_codecs =
      advertised_stream_codecs("tiles", host, viewer);
  expect(tile_codecs.size() == 1 && tile_codecs[0] == "tiles",
         "tiles mode advertises only tiles");

  const std::vector<std::string> stream_codecs =
      advertised_stream_codecs("stream", host, viewer);
  expect(contains(stream_codecs, "av1"),
         "stream mode still advertises the stream encoders");
  expect(contains(stream_codecs, "tiles"),
         "stream mode also advertises the manual tile choice");
  expect(stream_codecs.back() == "tiles",
         "tiles stays last in stream mode");

  stream_codec_capabilities h264_only_viewer;
  h264_only_viewer.h264 = true;
  const std::vector<std::string> mixed_viewer =
      advertised_stream_codecs("auto", host, h264_only_viewer);
  expect(contains(mixed_viewer, "h264") && contains(mixed_viewer, "tiles") &&
             !contains(mixed_viewer, "av1"),
         "auto intersects the host encoders with what the viewer decodes");
}

void test_stream_always_preference_overrides_mode() {
  using molink::stream_always_for;
  expect(stream_always_for("stream", "auto"),
         "stream + auto forces the stream");
  expect(!stream_always_for("stream", "tiles"),
         "an explicit tiles preference wins over a stream default");
  expect(!stream_always_for("auto", "auto"),
         "auto leaves the adaptive policy in charge");
  expect(!stream_always_for("auto", "tiles"),
         "auto + tiles never forces the stream");
  expect(!stream_always_for("tiles", "auto"),
         "tiles never forces the stream");
  expect(!stream_always_for("tiles", "tiles"),
         "tiles + tiles never forces the stream");
  expect(!stream_always_for("mixed", "auto"),
         "the legacy mixed spelling normalises to auto, not stream");
}

void test_explicit_codec_locks_the_stream() {
  using molink::effective_no_subsampling;
  using molink::is_explicit_stream_codec;
  using molink::stream_always_for;
  using molink::stream_locked_for;
  using molink::stream_codec_forces_420;

  for (const char* codec : {"av1", "h264", "vp9", "vp8"}) {
    expect(is_explicit_stream_codec(codec), "a real encoder is explicit");
    expect(stream_always_for("auto", codec),
           "an explicit encoder forces the stream even in auto mode");
    expect(stream_always_for("tiles", codec),
           "an explicit encoder wins over the tiles video mode");
    expect(stream_locked_for(codec),
           "an explicit encoder locks the stream path");
  }
  expect(!is_explicit_stream_codec("auto"), "auto is not an encoder");
  expect(!is_explicit_stream_codec("tiles"), "tiles is not an encoder");
  expect(!stream_locked_for("auto"), "auto may adapt between tiles and video");
  expect(!stream_locked_for("tiles"), "an explicit tiles choice is not locked");
  expect(stream_always_for("stream", "tiles") == false,
         "the manual tiles choice still wins over the stream default");

  // truecolor (4:4:4 / no subsampling) and an explicit encoder are mutually
  // exclusive: the encoder's 4:2:0 wins, so the stream stays on.
  expect(stream_codec_forces_420("vp9"), "VP9 is a 4:2:0 encoder");
  expect(effective_no_subsampling(true, "vp9") == false,
         "truecolor + VP9 resolves to 4:2:0, not tiles");
  expect(effective_no_subsampling(true, "auto"),
         "truecolor without a pinned encoder keeps the tile path");
  expect(effective_no_subsampling(false, "vp9") == false,
         "a non-truecolor request is never forced back to tiles");
}

void test_auto_releases_stream_always() {
  using molink::apply_video_mode;
  fake_capture capture;
  apply_video_mode(capture, "auto", "auto", 20);
  expect(capture.stream_always_calls == 1,
         "the supervisor applies the video mode to the capture");
  expect(!capture.last_stream_always,
         "auto leaves stream_always false for the adaptive policy");
  expect(!capture.last_stream_locked,
         "auto never locks the stream path");
  expect(capture.last_enter_percent == 20,
         "the movement threshold is still applied");

  apply_video_mode(capture, "auto", "vp9", 20);
  expect(capture.last_stream_always,
         "an explicit codec pins the stream even in auto mode");
  expect(capture.last_stream_locked,
         "an explicit codec locks out the tile fallback");

  apply_video_mode(capture, "auto", "vp9", 20, false, false);
  expect(!capture.last_stream_locked,
         "an encoder this host cannot build does not lock the path");

  apply_video_mode(capture, "stream", "auto", 20);
  expect(capture.last_stream_always,
         "stream pins stream_always true");
  expect(!capture.last_stream_locked,
         "the stream mode still lets the adaptive policy own the lock");
  expect(capture.last_stream_fallback,
         "stream + auto enables the host fallback ladder");

  apply_video_mode(capture, "stream", "tiles", 20);
  expect(!capture.last_stream_always,
         "picking tiles in the toolbar releases the forced stream");
  expect(!capture.last_stream_fallback,
         "the tiles codec also releases the host fallback ladder");

  apply_video_mode(capture, "stream", "tiles", 20, true);
  expect(capture.last_stream_always,
         "the secure desktop still forces the stream over a tiles preference");
  expect(capture.last_stream_fallback,
         "the secure desktop also uses the host fallback ladder");

  apply_video_mode(capture, "tiles", "auto", 20);
  expect(!capture.last_stream_always,
         "tiles also releases the forced stream");
  expect(!capture.last_stream_fallback,
         "tiles mode never uses the host fallback ladder");

  apply_video_mode(capture, "stream", "vp9", 20);
  expect(capture.last_stream_always && capture.last_stream_locked,
         "an explicit stream codec pins and locks the stream");
  expect(!capture.last_stream_fallback,
         "an explicit codec is strict and never substituted");
}

void test_apply_video_choice_matches_both_paths() {
  using molink::apply_video_choice;

  // Settings page "仅使用视频流" with auto codec: pins the stream and nudges
  // it on, without locking a specific encoder.
  fake_capture capture;
  apply_video_choice(capture, "stream", "auto");
  expect(capture.last_stream_always,
         "stream mode pins stream_always through apply_video_choice");
  expect(!capture.last_stream_locked,
         "auto codec does not lock a specific encoder");
  expect(capture.last_stream_fallback,
         "stream + auto uses the host fallback ladder");
  expect(capture.request_stream_calls == 1,
         "a non-tiles choice requests the stream immediately");

  // Picking an explicit encoder locks the stream and enables only that rung.
  fake_capture pinned;
  apply_video_choice(pinned, "stream", "vp9");
  expect(pinned.last_stream_always && pinned.last_stream_locked,
         "an explicit encoder pins and locks the stream");
  expect(!pinned.last_stream_fallback,
         "an explicit encoder does not fall back to another rung");
  expect(pinned.vp9_allowed && !pinned.av1_allowed &&
             !pinned.h264_allowed && !pinned.vp8_allowed,
         "only the pinned encoder is allowed");
  expect(pinned.request_stream_calls == 1,
         "the explicit encoder requests the stream");

  // Auto keeps the movement heuristic in charge (stream_always false) but
  // the settings save still applies the codec allow bits.
  fake_capture auto_mode;
  auto_mode.av1_allowed = auto_mode.h264_allowed = auto_mode.vp9_allowed =
      auto_mode.vp8_allowed = true;
  apply_video_choice(auto_mode, "auto", "auto");
  expect(!auto_mode.last_stream_always && !auto_mode.last_stream_locked,
         "auto leaves stream_always/locked false so tiles can start");
  expect(auto_mode.av1_allowed && auto_mode.h264_allowed &&
             auto_mode.vp9_allowed && auto_mode.vp8_allowed,
         "auto codec keeps the supervisor's encoder set");
  apply_video_choice(auto_mode, "auto", "h264");
  expect(auto_mode.last_stream_always && auto_mode.last_stream_locked,
         "an explicit codec wins even in auto mode");
  expect(auto_mode.h264_allowed && !auto_mode.av1_allowed &&
             !auto_mode.vp9_allowed && !auto_mode.vp8_allowed,
         "auto + explicit h264 enables only h264");

  // Tiles: no forced stream, every encoder closed, no stream nudge.
  fake_capture tiles;
  tiles.av1_allowed = tiles.h264_allowed = tiles.vp9_allowed =
      tiles.vp8_allowed = true;
  apply_video_choice(tiles, "tiles", "auto");
  expect(!tiles.last_stream_always && !tiles.last_stream_locked,
         "tiles mode releases the forced stream");
  expect(!tiles.av1_allowed && !tiles.h264_allowed && !tiles.vp9_allowed &&
             !tiles.vp8_allowed,
         "tiles mode closes every stream encoder");
  expect(tiles.request_stream_calls == 0,
         "tiles mode does not request the stream");

  // The explicit "tiles" codec preference wins over the stream mode.
  fake_capture no_tiles;
  no_tiles.av1_allowed = no_tiles.h264_allowed = no_tiles.vp9_allowed =
      no_tiles.vp8_allowed = true;
  apply_video_choice(no_tiles, "stream", "tiles");
  expect(!no_tiles.last_stream_always && !no_tiles.last_stream_locked,
         "the manual tiles codec wins over stream mode");
  expect(!no_tiles.av1_allowed && !no_tiles.h264_allowed &&
             !no_tiles.vp9_allowed && !no_tiles.vp8_allowed,
         "the tiles codec disables every stream encoder");
  expect(no_tiles.request_stream_calls == 0,
         "the tiles codec does not request the stream");
}

void test_refused_codecs_name_the_downgrade() {
  using molink::refused_stream_codecs;
  using molink::stream_codec_capabilities;

  stream_codec_capabilities host;
  stream_codec_capabilities viewer;
  viewer.av1 = viewer.vp9 = viewer.vp8 = viewer.h264 = true;

  // A build with no stream encoder at all refuses every codec the viewer
  // advertised, in preference order.
  std::vector<std::string> refused = refused_stream_codecs(host, viewer);
  expect(refused.size() == 4 && refused[0] == "av1" && refused[1] == "vp9" &&
             refused[2] == "vp8" && refused[3] == "h264",
         "every advertised codec is refused in preference order");

  // A fully capable host refuses nothing, so a legacy viewer's welcome is
  // unchanged.
  host.av1 = host.vp9 = host.vp8 = host.h264 = true;
  expect(refused_stream_codecs(host, viewer).empty(),
         "a host with every encoder refuses nothing");

  // Only the gap is named: an AV1-only host still explains the missing VP9.
  host = stream_codec_capabilities{};
  host.av1 = true;
  refused = refused_stream_codecs(host, viewer);
  expect(refused.size() == 3 && !contains(refused, "av1") &&
             contains(refused, "vp9") && contains(refused, "h264"),
         "a partial host names exactly the codecs it cannot encode");

  // An old viewer that only speaks H.264 is refused only when H.264 is gone.
  stream_codec_capabilities h264_viewer;
  h264_viewer.h264 = true;
  stream_codec_capabilities vp9_host;
  vp9_host.vp9 = true;
  refused = refused_stream_codecs(vp9_host, h264_viewer);
  expect(refused.size() == 1 && refused[0] == "h264",
         "a missing H.264 encoder is reported to an H.264-only viewer");
  expect(refused_stream_codecs(vp9_host, stream_codec_capabilities{}).empty(),
         "a viewer that asks for nothing is refused nothing");
}

void test_rtc_track_needs_an_h264_encoder() {
  using molink::rtc_track_usable;
  // The RTP track is H.264-only. A build with libdatachannel but no H.264
  // stream encoder used to advertise the track anyway; the browser built the
  // peer, it connected, and the canvas stayed black with no reason.
  expect(!rtc_track_usable(false, true),
         "a build without the media stack offers no track");
  expect(!rtc_track_usable(true, false),
         "a media stack without an H.264 encoder offers no track");
  expect(rtc_track_usable(true, true),
         "media stack plus H.264 encoder offers the track");
}


void test_stream_mode_gate_never_empties_allowed() {
  using molink::evaluate_stream_gate;
  using molink::host_stream_caps;
  using molink::stream_choice;
  using molink::stream_only_for;
  using molink::viewer_stream_caps;

  expect(stream_only_for("stream", "auto"), "stream + auto is stream-only");
  expect(stream_only_for("stream", "tiles") == false,
         "the manual tiles choice still wins over stream mode");
  expect(stream_only_for("auto", "auto") == false,
         "auto mode is not stream-only");

  host_stream_caps host;
  host.av1 = host.h264 = host.vp9 = host.vp8 = true;

  // 1. A viewer that declared no decoder flags (legacy / hello race).
  {
    const auto gate = evaluate_stream_gate(
        "stream", "auto", {}, host, /*av1_enabled=*/true,
        /*av1_auto=*/false, /*live=*/true, /*viewer_count=*/1,
        /*no_subsampling=*/false, /*secure_desktop=*/false);
    expect(gate.pinned_stream_mode, "stream + auto is pinned");
    expect(gate.stream_allowed, "stream mode keeps stream_allowed on");
    expect(!gate.plan.usable, "no declared decoder has no plan");
    expect(gate.has_keep(), "stream mode keeps host encoders when the plan is empty");
    expect(gate.keep_av1 && gate.keep_vp9 && gate.keep_vp8 && gate.keep_h264,
           "all host encoders are kept");
    expect(gate.fallback, "stream mode enables the host fallback ladder");
  }

  // 2. A viewer that declares a codec the host cannot serve: the tiles
  // fallback stays, otherwise the viewer gets a stream in a codec it cannot
  // decode (a black picture).
  {
    host_stream_caps h264_host;
    h264_host.h264 = true;
    viewer_stream_caps vp9_viewer;
    vp9_viewer.vp9 = true;
    const auto gate = evaluate_stream_gate(
        "stream", "auto", {vp9_viewer}, h264_host, /*av1_enabled=*/true,
        /*av1_auto=*/false, /*live=*/true, /*viewer_count=*/1,
        /*no_subsampling=*/false, /*secure_desktop=*/false);
    expect(!gate.plan.usable, "a coverage conflict has no usable plan");
    expect(gate.declared_without_plan, "the conflict is recorded");
    expect(gate.stream_allowed, "stream_allowed survives a coverage conflict");
    expect(!gate.has_keep(), "a coverage conflict hands the picture back to tiles");
    expect(!gate.fallback, "the host fallback ladder is off on a coverage conflict");
  }

  // 2b. A legacy viewer (declared nothing) plus a declaring viewer: the
  // legacy one takes the primary rung, so the plan is not a conflict and the
  // host keeps streaming for the page whose decoder probe has not reported.
  {
    host_stream_caps h264_host;
    h264_host.h264 = true;
    viewer_stream_caps vp9_viewer;
    vp9_viewer.vp9 = true;
    const auto gate = evaluate_stream_gate(
        "stream", "auto", {vp9_viewer, viewer_stream_caps{}}, h264_host,
        /*av1_enabled=*/true, /*av1_auto=*/false, /*live=*/true,
        /*viewer_count=*/2, /*no_subsampling=*/false, /*secure_desktop=*/false);
    expect(!gate.plan.usable, "the declared pair still has no usable plan");
    expect(!gate.declared_without_plan,
           "a legacy viewer keeps the plan out of the conflict branch");
    expect(gate.keep_h264 && !gate.keep_vp9,
           "the host keeps the encoders it can run for the legacy viewer");
    expect(gate.fallback, "the host fallback ladder stays on");
  }

  // 3. A 4:4:4 / truecolour request does not park the plan at unusable.
  {
    viewer_stream_caps vp9_viewer;
    vp9_viewer.vp9 = true;
    const auto gate = evaluate_stream_gate(
        "stream", "auto", {vp9_viewer}, host, /*av1_enabled=*/true,
        /*av1_auto=*/false, /*live=*/true, /*viewer_count=*/1,
        /*no_subsampling=*/true, /*secure_desktop=*/false);
    expect(!gate.no_subsampling_effective,
           "stream mode resolves a 4:4:4 request to the 4:2:0 stream");
    expect(gate.plan.usable && gate.stream == stream_choice::vp9,
           "the 4:2:0 plan still selects a stream codec");
    expect(gate.has_keep() && gate.fallback,
           "the kept encoder set is non-empty and fallback is on");
  }

  // 4. No viewers at all (warm-up / everyone idle-evicted).
  {
    const auto gate = evaluate_stream_gate(
        "stream", "auto", {}, host, /*av1_enabled=*/true,
        /*av1_auto=*/false, /*live=*/false, /*viewer_count=*/0,
        /*no_subsampling=*/false, /*secure_desktop=*/false);
    expect(gate.stream == stream_choice::none, "no viewers means no plan");
    expect(gate.stream_allowed, "stream_allowed is still on");
    expect(gate.has_keep(), "the host encoders are still allowed");
    expect(gate.fallback, "the host fallback ladder is still enabled");
  }

  // Non-stream modes keep the old tiles fallback when the plan is unusable.
  {
    viewer_stream_caps vp9_viewer;
    vp9_viewer.vp9 = true;
    host_stream_caps h264_host;
    h264_host.h264 = true;
    const auto gate = evaluate_stream_gate(
        "auto", "auto", {vp9_viewer}, h264_host, /*av1_enabled=*/true,
        /*av1_auto=*/false, /*live=*/true, /*viewer_count=*/1,
        /*no_subsampling=*/false, /*secure_desktop=*/false);
    expect(!gate.pinned_stream_mode, "auto mode is not pinned");
    expect(!gate.has_keep() && !gate.fallback,
           "auto mode still falls back to tiles on a conflict");
  }
}

void test_viewer_stream_codec_is_session_scoped_in_stream_mode() {
  using molink::resolve_viewer_stream_codec;
  const auto stream_tiles =
      resolve_viewer_stream_codec("stream", "auto", "tiles");
  expect(!stream_tiles.apply_global,
         "stream mode never rewrites the host global stream_codec");
  expect(stream_tiles.session_tiles,
         "the tiles choice is recorded for that session only");

  const auto stream_auto =
      resolve_viewer_stream_codec("stream", "auto", "auto");
  expect(!stream_auto.apply_global && !stream_auto.session_tiles,
         "stream mode clears the session tile override on auto");

  const auto auto_tiles =
      resolve_viewer_stream_codec("auto", "auto", "tiles");
  expect(auto_tiles.apply_global,
         "auto mode keeps the existing host-global codec behaviour");

  const auto host_tiles =
      resolve_viewer_stream_codec("stream", "tiles", "tiles");
  expect(host_tiles.apply_global,
         "a host already configured on tiles keeps the old path");
}

}  // namespace

int main() {
  test_settings_values_normalise();
  test_welcome_advertises_both_paths_in_auto();
  test_refused_codecs_name_the_downgrade();
  test_stream_always_preference_overrides_mode();
  test_explicit_codec_locks_the_stream();
  test_auto_releases_stream_always();
  test_apply_video_choice_matches_both_paths();
  test_rtc_track_needs_an_h264_encoder();
  test_stream_mode_gate_never_empties_allowed();
  test_viewer_stream_codec_is_session_scoped_in_stream_mode();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
