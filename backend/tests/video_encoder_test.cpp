// The unified encoder face: the ladder the capture walks and the backend list
// it can offer. No encoder library is needed -- this is the policy, not the
// codec.
#include <cstdio>
#include <string>
#include <vector>

#include "capture/av1_encoder.h"
#include "capture/video_encoder.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void test_ladder_order() {
  using molink::video_codec;
  const auto all = molink::video_ladder(true, true, true);
  expect(all.size() == 3, "a viewer set that decodes everything has three rungs");
  expect(all[0] == video_codec::av1_stream, "AV1 stream comes first");
  expect(all[1] == video_codec::h264_stream, "H.264 stream is the second rung");
  expect(all[2] == video_codec::av1_patches, "patches are the last rung");

  const auto h264_only = molink::video_ladder(false, true, false);
  expect(h264_only.size() == 1 && h264_only[0] == video_codec::h264_stream,
         "a viewer without AV1 gets the H.264 stream");

  const auto av1_only = molink::video_ladder(true, false, true);
  expect(av1_only.size() == 2 && av1_only[0] == video_codec::av1_stream &&
             av1_only[1] == video_codec::av1_patches,
         "a viewer without H.264 never sees it in the ladder");

  expect(molink::video_ladder(false, false, false).empty(),
         "no shared decoder leaves the ladder empty");
}

void test_backend_list_is_consistent() {
  const auto backends = molink::video_encoder_backends();
  for (const auto& backend : backends) {
    expect(!backend.id.empty(), "every backend has an id");
    expect(backend.available, "listed backends are available");
    expect(backend.av1_patches || backend.av1_stream || backend.h264_stream,
           "a backend that is listed covers at least one rung");
    if (backend.hardware) {
      expect(!backend.name.empty(), "hardware backends carry a display name");
    }
  }
  // The list must not claim a rung twice with contradictory hardware flags in
  // a way the caller could not resolve: the caller takes the first backend
  // that offers the rung, so a hardware entry has to sort first.
  bool seen_software = false;
  for (const auto& backend : backends) {
    if (!backend.hardware) seen_software = true;
    else expect(!seen_software, "hardware backends are listed before software");
  }
}

void test_host_fallback_ladder() {
  using molink::video_codec;
  std::vector<molink::video_encoder_backend> backends;
  molink::video_encoder_backend all;
  all.available = true;
  all.av1_stream = all.h264_stream = all.vp9_stream = all.vp8_stream = true;
  backends.push_back(all);

  const auto ladder = molink::host_fallback_stream_ladder(true, backends);
  expect(ladder.size() == 4, "host ladder has all four stream codecs");
  expect(ladder[0] == video_codec::av1_stream, "AV1 comes first");
  expect(ladder[1] == video_codec::vp9_stream, "VP9 comes second");
  expect(ladder[2] == video_codec::vp8_stream, "VP8 comes third");
  expect(ladder[3] == video_codec::h264_stream, "H.264 comes last");

  const auto no_av1 = molink::host_fallback_stream_ladder(false, backends);
  expect(no_av1.size() == 3 && no_av1[0] == video_codec::vp9_stream,
         "AV1 switched off drops that rung");

  std::vector<molink::video_encoder_backend> vpx_only;
  molink::video_encoder_backend vpx;
  vpx.available = true;
  vpx.vp9_stream = vpx.vp8_stream = true;
  vpx_only.push_back(vpx);
  const auto host_vpx = molink::host_fallback_stream_ladder(true, vpx_only);
  expect(host_vpx.size() == 2 && host_vpx[0] == video_codec::vp9_stream &&
             host_vpx[1] == video_codec::vp8_stream,
         "a VPX-only host falls back to VP9 then VP8");

  std::vector<molink::video_encoder_backend> unavailable;
  molink::video_encoder_backend off;
  off.available = false;
  off.av1_stream = true;
  unavailable.push_back(off);
  expect(molink::host_fallback_stream_ladder(true, unavailable).empty(),
         "unavailable backends never enter the fallback ladder");
}

void test_codec_names() {
  using molink::video_codec;
  expect(std::string(molink::video_codec_name(video_codec::av1_patches)) ==
             "av1-patches",
         "av1 patches name");
  expect(std::string(molink::video_codec_name(video_codec::av1_stream)) ==
             "av1-stream",
         "av1 stream name");
  expect(std::string(molink::video_codec_name(video_codec::h264_stream)) ==
             "h264-stream",
         "h264 stream name");
}

/// The base class answers "no" for halves a backend does not implement, so the
/// capture can call either method on any encoder.
void test_base_defaults() {
  struct patches_only final : molink::video_encoder {
    molink::video_codec codec() const override {
      return molink::video_codec::av1_patches;
    }
  };
  patches_only encoder;
  std::vector<uint8_t> out;
  bool keyframe = false;
  std::string error;
  const uint8_t pixel[4] = {0, 0, 0, 255};
  expect(!encoder.encode_stream(pixel, 4, 1, 1, 30, true, out, keyframe, error),
         "a patches-only backend refuses the stream call");
  expect(!error.empty(), "and says why");
  error.clear();
  expect(!encoder.encode_intra(pixel, 4, 1, 1, 30, out, error),
         "the base class refuses an intra call the backend does not implement");
  expect(!error.empty(), "and says why");
  expect(!encoder.hardware(), "backends are software unless they say otherwise");
}

/// In-place bitrate changes are opt-in: a backend that cannot reconfigure its
/// rate control says so, and the capture rebuilds it instead.
void test_stream_bitrate_default() {
  struct stream_only final : molink::av1_stream_encoder {
    molink::video_codec codec() const override {
      return molink::video_codec::av1_stream;
    }
    bool encode_stream(const uint8_t*, std::size_t, int, int, int, bool,
                       std::vector<uint8_t>&, bool&, std::string&) override {
      return true;
    }
  };
  stream_only encoder;
  expect(!encoder.set_bitrate(2000),
         "the base stream interface refuses an unsupported rate change");
}


void test_stream_mode_ladder_fallback() {
  using molink::video_codec;
  const std::vector<video_codec> host_ladder = {video_codec::vp9_stream};
  // Allowed set empty, stream_always set: the host fallback ladder wins even
  // when stream_fallback has not been published yet.
  const auto fallback = molink::choose_stream_ladder(
      {}, /*stream_fallback=*/false, /*stream_always=*/true, host_ladder,
      /*forced_or_secure=*/false);
  expect(fallback.size() == 1 && fallback[0] == video_codec::vp9_stream,
         "stream_always adopts the host fallback ladder");

  // Neither stream-only flag: an empty allowed set stays empty (tiles).
  const auto tiles = molink::choose_stream_ladder(
      {}, /*stream_fallback=*/false, /*stream_always=*/false, host_ladder,
      /*forced_or_secure=*/false);
  expect(tiles.empty(), "adaptive mode still falls back to tiles");

  // An allowed set is never replaced by the host ladder.
  const std::vector<video_codec> allowed = {video_codec::h264_stream};
  const auto kept = molink::choose_stream_ladder(
      allowed, /*stream_fallback=*/true, /*stream_always=*/true, host_ladder,
      /*forced_or_secure=*/false);
  expect(kept.size() == 1 && kept[0] == video_codec::h264_stream,
         "an explicit allowed ladder is kept as-is");

  // Only a host with no stream encoder at all leaves the ladder empty.
  const auto none = molink::choose_stream_ladder(
      {}, /*stream_fallback=*/true, /*stream_always=*/true, {},
      /*forced_or_secure=*/false);
  expect(none.empty(), "an encoder-less host yields an empty ladder");

  const auto secure = molink::choose_stream_ladder(
      {}, /*stream_fallback=*/false, /*stream_always=*/false, {},
      /*forced_or_secure=*/true);
  expect(secure.size() == 2 && secure[0] == video_codec::vp9_stream &&
             secure[1] == video_codec::h264_stream,
         "the secure desktop keeps its browser-decodable fallback");
}

}  // namespace

int main() {
  test_ladder_order();
  test_backend_list_is_consistent();
  test_host_fallback_ladder();
  test_stream_mode_ladder_fallback();
  test_codec_names();
  test_base_defaults();
  test_stream_bitrate_default();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
