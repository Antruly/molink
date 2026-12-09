#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "capture/stream_routing.h"

namespace {

int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

molink::viewer_stream_caps viewer(bool av1, bool vp9, bool vp8, bool h264) {
  molink::viewer_stream_caps caps;
  caps.av1 = av1;
  caps.vp9 = vp9;
  caps.vp8 = vp8;
  caps.h264 = h264;
  return caps;
}

molink::host_stream_caps host(bool av1, bool vp9, bool vp8, bool h264,
                              bool av1_hardware = false) {
  molink::host_stream_caps caps;
  caps.av1 = av1;
  caps.vp9 = vp9;
  caps.vp8 = vp8;
  caps.h264 = h264;
  caps.av1_hardware = av1_hardware;
  return caps;
}

using molink::stream_choice;

void test_one_viewer_gets_one_primary() {
  const auto plan = molink::plan_stream_routing(
      {viewer(false, true, false, false)}, host(false, true, false, true),
      /*av1_auto=*/false, stream_choice::none, /*explicit_pin=*/false);
  expect(plan.usable, "a VP9-only viewer and a VP9 host can stream");
  expect(plan.primary == stream_choice::vp9, "the primary is the viewer's codec");
  expect(plan.secondary == stream_choice::none,
         "one codec covering everyone needs no second encoder");
}

void test_widest_viewer_is_the_primary() {
  const auto plan = molink::plan_stream_routing(
      {viewer(true, true, true, true)}, host(true, true, false, true, true),
      /*av1_auto=*/true, stream_choice::none, /*explicit_pin=*/false);
  expect(plan.usable, "a viewer that decodes everything streams");
  expect(plan.primary == stream_choice::av1,
         "hardware AV1 is still the first rung");
  expect(plan.secondary == stream_choice::none,
         "no second encoder for a single capable viewer");
}

void test_union_covers_two_viewers() {
  const auto plan = molink::plan_stream_routing(
      {viewer(false, true, false, false), viewer(false, false, false, true)},
      host(false, true, false, true), /*av1_auto=*/false, stream_choice::none,
      /*explicit_pin=*/false);
  expect(plan.usable, "VP9 + H.264 viewers are covered by two rungs");
  expect(plan.primary == stream_choice::vp9,
         "the higher priority rung is the primary");
  expect(plan.secondary == stream_choice::h264,
         "the other viewer's rung is the secondary");
}

void test_av1_union_does_not_need_every_viewer() {
  const auto plan = molink::plan_stream_routing(
      {viewer(true, false, false, false), viewer(false, false, false, true)},
      host(true, true, false, true, /*av1_hardware=*/true),
      /*av1_auto=*/true, stream_choice::none, /*explicit_pin=*/false);
  expect(plan.usable, "AV1 primary plus H.264 secondary covers both viewers");
  expect(plan.primary == stream_choice::av1,
         "the AV1 viewer gets the hardware encoder");
  expect(plan.secondary == stream_choice::h264,
         "the H.264 viewer gets the second rung");
}

void test_av1_off_leaves_the_av1_viewer_uncovered() {
  const auto plan = molink::plan_stream_routing(
      {viewer(true, false, false, false), viewer(false, false, false, true)},
      host(true, true, false, true, /*av1_hardware=*/true),
      /*av1_auto=*/false, stream_choice::none, /*explicit_pin=*/false);
  expect(!plan.usable,
         "with AV1 off, the AV1-only viewer has no decodable rung; tiles");
}

void test_three_viewers_need_two_rungs() {
  // Browser, phone and a decoder that only knows H.264: AV1 serves the first
  // two, H.264 the third.
  const auto plan = molink::plan_stream_routing(
      {viewer(true, true, false, true), viewer(false, true, false, true),
       viewer(false, false, false, true)},
      host(true, true, false, true, true), /*av1_auto=*/true,
      stream_choice::none, /*explicit_pin=*/false);
  expect(plan.usable, "AV1 + H.264 cover the three-viewer set");
  expect(plan.primary == stream_choice::av1, "the primary stays the best rung");
  expect(plan.secondary == stream_choice::h264,
         "the secondary is the rung that covers the remaining viewers");
}

void test_uncovered_three_codec_set_stays_on_tiles() {
  const auto plan = molink::plan_stream_routing(
      {viewer(true, false, false, false), viewer(false, false, true, false),
       viewer(false, false, false, true)},
      host(true, true, true, true, true), /*av1_auto=*/true,
      stream_choice::none, /*explicit_pin=*/false);
  expect(!plan.usable,
         "AV1 + VP8 leaves the H.264 viewer uncovered (only two encoders)");
}

void test_a_rung_everyone_shares_wins() {
  const auto plan = molink::plan_stream_routing(
      {viewer(false, true, false, true), viewer(false, false, false, true)},
      host(false, true, false, true), /*av1_auto=*/false,
      stream_choice::none, /*explicit_pin=*/false);
  expect(plan.usable, "a shared H.264 rung streams");
  expect(plan.primary == stream_choice::vp9,
         "the best rung any viewer decodes is the primary");
  expect(plan.secondary == stream_choice::h264,
         "a viewer without VP9 is carried by the secondary");
}

void test_explicit_pin_is_strict() {
  const std::vector<molink::viewer_stream_caps> viewers = {
      viewer(false, true, false, false), viewer(false, false, false, true)};
  const auto covered = molink::plan_stream_routing(
      {viewer(false, false, false, true)}, host(false, true, false, true),
      /*av1_auto=*/false, stream_choice::h264, /*explicit_pin=*/true);
  expect(covered.usable, "a pinned codec every viewer decodes is used");
  expect(covered.primary == stream_choice::h264, "the pin is the primary");
  expect(covered.secondary == stream_choice::none,
         "a pin never brings a second encoder");

  const auto mixed = molink::plan_stream_routing(
      viewers, host(false, true, false, true), /*av1_auto=*/false,
      stream_choice::vp9, /*explicit_pin=*/true);
  expect(!mixed.usable,
         "a pinned codec one viewer cannot decode is refused, not substituted");

  const auto missing = molink::plan_stream_routing(
      {viewer(false, true, false, false)}, host(false, false, false, true),
      /*av1_auto=*/false, stream_choice::vp9, /*explicit_pin=*/true);
  expect(!missing.usable,
         "a pinned codec this host cannot encode is refused");
}

void test_empty_inputs() {
  const auto none = molink::plan_stream_routing(
      {}, host(true, true, true, true, true), /*av1_auto=*/true,
      stream_choice::none, /*explicit_pin=*/false);
  expect(!none.usable, "no viewers, no stream");

  const auto blind = molink::plan_stream_routing(
      {viewer(false, false, false, false)}, host(true, true, true, true, true),
      /*av1_auto=*/true, stream_choice::none, /*explicit_pin=*/false);
  expect(!blind.usable,
         "a viewer that decodes nothing cannot have the stream started");
}

// The send side, not the supervisor: given a frame the capture encoded twice,
// does each viewer get the rung it advertised? The supervisor's plan only says
// two encoders are wanted; this is the per-viewer pick that decides which
// bytes actually leave for each session.
void test_payload_codecs_map_to_rungs() {
  const uint8_t vp9 = static_cast<uint8_t>(molink::protocol::codec::vp9_stream);
  const uint8_t vp8 = static_cast<uint8_t>(molink::protocol::codec::vp8_stream);
  const uint8_t h264 = static_cast<uint8_t>(molink::protocol::codec::h264_stream);
  const uint8_t av1 = static_cast<uint8_t>(molink::protocol::codec::av1_stream);
  const uint8_t bgra = static_cast<uint8_t>(molink::protocol::codec::bgra);
  expect(molink::payload_stream_choice(vp9) == stream_choice::vp9,
         "vp9_stream maps to the VP9 rung");
  expect(molink::payload_stream_choice(vp8) == stream_choice::vp8,
         "vp8_stream maps to the VP8 rung");
  expect(molink::payload_stream_choice(h264) == stream_choice::h264,
         "h264_stream maps to the H.264 rung");
  expect(molink::payload_stream_choice(av1) == stream_choice::av1,
         "av1_stream maps to the AV1 rung");
  expect(molink::payload_stream_choice(bgra) == stream_choice::none,
         "a tile codec is never a stream rung");
  expect(molink::payload_stream_choice(0) == stream_choice::none,
         "an empty/unknown codec is never stream-decoded");
  expect(std::string(molink::stream_choice_name(stream_choice::vp9)) == "vp9" &&
             std::string(molink::stream_choice_name(stream_choice::none)) ==
                 "none",
         "the stats JSON names are stable");
}

void test_two_viewers_take_their_own_rung() {
  // One captured picture encoded twice: primary VP9, variant H.264.
  const uint8_t codecs[] = {
      static_cast<uint8_t>(molink::protocol::codec::vp9_stream),
      static_cast<uint8_t>(molink::protocol::codec::h264_stream),
  };
  const auto codec_at = [&codecs](int i) { return codecs[i]; };
  expect(molink::choose_payload_index(viewer(false, true, false, false), 2,
                                     codec_at) == 0,
         "a VP9 viewer takes the primary");
  expect(molink::choose_payload_index(viewer(false, false, false, true), 2,
                                     codec_at) == 1,
         "an H.264-only viewer takes the variant, not the primary");
  expect(molink::choose_payload_index(viewer(false, true, false, true), 2,
                                     codec_at) == 0,
         "a viewer that decodes both still takes the primary");
  expect(molink::choose_payload_index(viewer(false, false, false, false), 2,
                                     codec_at) == -1,
         "a viewer that decodes neither gets no stream payload");
  // Removing one viewer from the set must not change the other's pick: the
  // frame still carries both rungs, and the selection is per viewer.
  expect(molink::choose_payload_index(viewer(false, true, false, false), 2,
                                     codec_at) == 0,
         "the H.264 viewer leaving leaves the VP9 viewer on the primary");
}

void test_variant_order_does_not_beat_the_primary() {
  // AV1 primary with a VP9 variant: the AV1 viewer must not be demoted to the
  // variant just because the variants are walked first.
  const uint8_t codecs[] = {
      static_cast<uint8_t>(molink::protocol::codec::av1_stream),
      static_cast<uint8_t>(molink::protocol::codec::vp9_stream),
  };
  const auto codec_at = [&codecs](int i) { return codecs[i]; };
  expect(molink::choose_payload_index(viewer(true, true, false, false), 2,
                                     codec_at) == 0,
         "AV1 and VP9 both decodable: still the AV1 primary");
  expect(molink::choose_payload_index(viewer(false, true, false, false), 2,
                                     codec_at) == 1,
         "VP9-only viewer falls to the second rung");
  // A payload the viewer cannot decode must not be chosen even when it is the
  // only one left (tiles are the caller's fallback, not a silent mislabel).
  expect(molink::choose_payload_index(viewer(false, false, false, false), 2,
                                     codec_at) == -1,
         "no decodable rung is reported as none");
}

void test_primary_leaving_promotes_the_secondary() {
  using molink::plan_stream_switch;
  using molink::stream_switch_action;
  // The two-viewer state first: a VP9 primary with a VP8 secondary so the
  // viewer that cannot decode VP9 still gets a picture.
  const auto both = molink::plan_stream_routing(
      {viewer(false, true, true, false), viewer(false, false, true, false)},
      host(false, true, true, false), /*av1_auto=*/false, stream_choice::none,
      /*explicit_pin=*/false);
  expect(both.primary == stream_choice::vp9 && both.secondary == stream_choice::vp8,
         "two viewers route VP9 primary + VP8 secondary");
  // The VP9 viewer disconnects; what is left is the rung the secondary
  // already encodes.
  const auto left = molink::plan_stream_routing(
      {viewer(false, false, true, false)}, host(false, true, true, false),
      /*av1_auto=*/false, stream_choice::none, /*explicit_pin=*/false);
  expect(left.primary == stream_choice::vp8 && left.secondary == stream_choice::none,
         "the remaining viewer's rung becomes the primary");
  expect(plan_stream_switch(left.primary, both.primary, /*have_secondary=*/true,
                            both.secondary) ==
             stream_switch_action::promote_secondary,
         "the live VP8 secondary is promoted, not rebuilt");
  expect(plan_stream_switch(stream_choice::vp8, stream_choice::vp8, true,
                            stream_choice::vp9) == stream_switch_action::keep,
         "an unchanged front rung keeps the live encoder");
  expect(plan_stream_switch(stream_choice::h264, stream_choice::vp9, true,
                            stream_choice::vp8) ==
             stream_switch_action::rebuild,
         "a rung neither live encoder produces is rebuilt");
  expect(plan_stream_switch(stream_choice::vp8, stream_choice::vp9, false,
                            stream_choice::vp9) ==
             stream_switch_action::rebuild,
         "no live secondary means no promotion");
  // The reverse direction: the VP8 viewer leaves and the front rung is back
  // to AV1, which no live encoder produces.
  expect(plan_stream_switch(stream_choice::av1, stream_choice::vp8, true,
                            stream_choice::vp9) ==
             stream_switch_action::rebuild,
         "widening back to AV1 needs a new encoder");
}

}  // namespace

int main() {
  test_one_viewer_gets_one_primary();
  test_widest_viewer_is_the_primary();
  test_union_covers_two_viewers();
  test_av1_union_does_not_need_every_viewer();
  test_av1_off_leaves_the_av1_viewer_uncovered();
  test_three_viewers_need_two_rungs();
  test_uncovered_three_codec_set_stays_on_tiles();
  test_a_rung_everyone_shares_wins();
  test_explicit_pin_is_strict();
  test_empty_inputs();
  test_payload_codecs_map_to_rungs();
  test_two_viewers_take_their_own_rung();
  test_variant_order_does_not_beat_the_primary();
  test_primary_leaving_promotes_the_secondary();
  std::printf("stream_routing: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
