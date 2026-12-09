// Two stream encoders alive at once, over the same frames.
//
// The session's union routing (stream_routing.h) only pays off when the host
// really runs a second encoder next to the primary: the capture builds one
// encoder per rung and feeds every frame to both. Until now that was measured
// one codec at a time. This test keeps a VP9 and a VP8 libvpx encoder side by
// side, encodes the same BGRA frames through both, decodes each bitstream back
// with libvpx and checks the chains stay independent:
//
//   - both produce packets that decode at the frame size;
//   - the decoded picture carries the moving box where it was drawn, for both;
//   - forcing a keyframe on one leaves the other's picture a delta;
//   - a budget change on one keeps the other's chain decodable.
//
// `--bench` runs the same pair at 1920x1080 for 60 frames and prints per-frame
// cost, because "two software encoders fit the frame budget" is a CPU question
// only the machine in front of you can answer. It is not part of `ctest`.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "capture/av1_encoder.h"
#include "capture/vpx_stream_encoder.h"

#if MOLINK_HAVE_VPX

#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

namespace {

using steady = std::chrono::steady_clock;

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void note(const std::string& text) { std::fprintf(stderr, "  %s\n", text.c_str()); }

double elapsed_ms(steady::time_point start) {
  return std::chrono::duration<double, std::milli>(steady::now() - start)
      .count();
}

double median(std::vector<double> values) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  const std::size_t mid = values.size() / 2;
  if (values.size() % 2 == 1) return values[mid];
  return (values[mid - 1] + values[mid]) / 2;
}

double percentile(const std::vector<double>& sorted, double fraction) {
  if (sorted.empty()) return 0;
  std::size_t index =
      static_cast<std::size_t>(fraction * static_cast<double>(sorted.size()));
  if (index >= sorted.size()) index = sorted.size() - 1;
  return sorted[index];
}

/// A dark desktop with a bright square that moves every frame, so both
/// encoders see one real change per picture and the decoded luma tells whether
/// the square arrived where it was drawn. The rest of the picture carries the
/// two things a real desktop puts in front of an encoder: flat panels with
/// thin borders and a band of text-like stripes, so the bitrate is not the
/// trivial one of an empty screen.
constexpr int kBoxSize = 64;
constexpr uint8_t kBackground = 24;
constexpr uint8_t kBox = 235;

struct box_rect {
  int x;
  int y;
};

box_rect box_for(int width, int height, int frame) {
  const int travel = std::max(1, width - kBoxSize);
  return {(frame * 37) % travel, height / 3};
}

void paint(std::vector<uint8_t>& bgra, int width, int height, int frame) {
  bgra.assign(static_cast<std::size_t>(width) * height * 4, kBackground);
  const int stripe_top = height * 2 / 3;
  for (int y = 0; y < height; ++y) {
    uint8_t* row = bgra.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x) {
      uint8_t* px = row + static_cast<std::size_t>(x) * 4;
      int shade = kBackground;
      if (y < stripe_top) {
        // Three flat panels, separated by thin bright borders.
        const int panel = (x * 3) / width;
        shade = static_cast<uint8_t>(48 + panel * 34);
        if ((x * 3) % std::max(1, width) < 2 || y == 0) shade = 200;
      } else if ((y / 3 + x / 5) % 4 == 0) {
        // Text-like stripes: high-frequency edges, which is where tiles and
        // stream encoders differ most.
        shade = 215;
      }
      px[0] = px[1] = px[2] = static_cast<uint8_t>(shade);
      px[3] = 255;
    }
  }
  const box_rect box = box_for(width, height, frame);
  for (int y = box.y; y < box.y + kBoxSize && y < height; ++y) {
    uint8_t* row = bgra.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = box.x; x < box.x + kBoxSize && x < width; ++x) {
      uint8_t* px = row + static_cast<std::size_t>(x) * 4;
      px[0] = px[1] = px[2] = kBox;
      px[3] = 255;
    }
  }
}

/// One libvpx decoder for the bitstream the matching encoder produces. Each
/// stream keeps its own decoder, exactly like two viewers in different
/// browsers.
class stream_decoder {
 public:
  explicit stream_decoder(molink::video_codec codec)
      : iface_(codec == molink::video_codec::vp9_stream ? vpx_codec_vp9_dx()
                                                       : vpx_codec_vp8_dx()) {}
  ~stream_decoder() {
    if (open_) vpx_codec_destroy(&ctx_);
  }

  stream_decoder(const stream_decoder&) = delete;
  stream_decoder& operator=(const stream_decoder&) = delete;

  bool open(std::string& error) {
    if (vpx_codec_dec_init(&ctx_, iface_, nullptr, 0) != VPX_CODEC_OK) {
      error = "vpx decode init failed";
      return false;
    }
    open_ = true;
    return true;
  }

  /// Decodes one packet and returns the newest picture, or null when the
  /// decoder wants more data. The picture stays valid until the next decode.
  const vpx_image_t* decode(const std::vector<uint8_t>& packet,
                            std::string& error) {
    if (packet.empty()) return nullptr;
    if (vpx_codec_decode(&ctx_, packet.data(),
                         static_cast<unsigned int>(packet.size()), nullptr,
                         0) != VPX_CODEC_OK) {
      error = std::string("vpx decode failed: ") +
              (vpx_codec_error(&ctx_) != nullptr ? vpx_codec_error(&ctx_)
                                                 : "unknown");
      return nullptr;
    }
    vpx_codec_iter_t iter = nullptr;
    return vpx_codec_get_frame(&ctx_, &iter);
  }

 private:
  vpx_codec_iface_t* iface_ = nullptr;
  vpx_codec_ctx_t ctx_{};
  bool open_ = false;
};

/// Mean luma of a square of @p size pixels at (x, y), clipped to the picture.
int mean_luma(const vpx_image_t* image, int x, int y, int size) {
  const int w = static_cast<int>(image->d_w);
  const int h = static_cast<int>(image->d_h);
  int sum = 0;
  int count = 0;
  for (int row = y; row < y + size && row < h; ++row) {
    const uint8_t* line =
        image->planes[VPX_PLANE_Y] +
        static_cast<std::size_t>(row) * image->stride[VPX_PLANE_Y];
    for (int col = x; col < x + size && col < w; ++col) {
      sum += line[col];
      ++count;
    }
  }
  return count > 0 ? sum / count : 0;
}

struct encoder_slot {
  const char* name = "";
  molink::video_codec codec = molink::video_codec::vp9_stream;
  std::shared_ptr<molink::av1_stream_encoder> encoder;
  std::unique_ptr<stream_decoder> decoder;

  std::vector<double> encode_ms;
  std::vector<double> decode_ms;
  long long bytes = 0;
  int packets = 0;
  int keyframes = 0;

  bool build(int threads, int kbps, std::string& error) {
    molink::av1_encoder_config config;
    config.device = "auto";
    config.threads = threads;
    config.max_bitrate_kbps = kbps;
    encoder = molink::make_vpx_stream_encoder(config, codec, &error);
    if (encoder == nullptr) return false;
    decoder = std::make_unique<stream_decoder>(codec);
    return decoder->open(error);
  }

  bool alive() const { return encoder != nullptr && decoder != nullptr; }
};

/// Encodes @p pixels on both encoders, in the same order the capture uses
/// (primary first, then the secondary rung), and decodes each packet. Returns
/// the two decoded pictures through @p images; a null picture is a failure.
struct frame_result {
  bool ok = true;
  bool vp9_keyframe = false;
  bool vp8_keyframe = false;
  const vpx_image_t* vp9_image = nullptr;
  const vpx_image_t* vp8_image = nullptr;
};

frame_result encode_pair(encoder_slot& vp9, encoder_slot& vp8,
                         const std::vector<uint8_t>& pixels, int width,
                         int height, int frame, bool vp9_keyframe,
                         bool vp8_keyframe) {
  frame_result result;
  const std::size_t stride = static_cast<std::size_t>(width) * 4;
  for (encoder_slot* slot : {&vp9, &vp8}) {
    const bool want_keyframe = slot == &vp9 ? vp9_keyframe : vp8_keyframe;
    std::vector<uint8_t> packet;
    bool out_keyframe = false;
    std::string error;
    const auto encode_start = steady::now();
    const bool encoded = slot->encoder->encode_stream(
        pixels.data(), stride, width, height, 32, frame == 0 || want_keyframe,
        packet, out_keyframe, error);
    slot->encode_ms.push_back(elapsed_ms(encode_start));
    if (!encoded) {
      note(std::string(slot->name) + " encode failed: " + error);
      result.ok = false;
      return result;
    }
    if (packet.empty()) {
      note(std::string(slot->name) + " held the picture on frame " +
           std::to_string(frame));
      result.ok = false;
      return result;
    }
    ++slot->packets;
    slot->bytes += static_cast<long long>(packet.size());
    if (out_keyframe) ++slot->keyframes;

    const auto decode_start = steady::now();
    const vpx_image_t* image = slot->decoder->decode(packet, error);
    slot->decode_ms.push_back(elapsed_ms(decode_start));
    if (image == nullptr) {
      note(std::string(slot->name) + " did not decode: " + error);
      result.ok = false;
      return result;
    }
    if (slot == &vp9) {
      result.vp9_keyframe = out_keyframe;
      result.vp9_image = image;
    } else {
      result.vp8_keyframe = out_keyframe;
      result.vp8_image = image;
    }
  }
  return result;
}

void print_slot(const encoder_slot& slot) {
  std::vector<double> sorted_encode = slot.encode_ms;
  std::sort(sorted_encode.begin(), sorted_encode.end());
  const double encode_median = median(slot.encode_ms);
  const double per_frame_kb =
      slot.packets > 0 ? double(slot.bytes) / slot.packets / 1024.0 : 0;
  std::printf("%-3s encode median %6.1f ms  p95 %6.1f ms  %6.1f fps  "
              "decode median %5.1f ms  %6.1f KB/frame\n",
              slot.name, encode_median, percentile(sorted_encode, 0.95),
              encode_median > 0 ? 1000.0 / encode_median : 0,
              median(slot.decode_ms), per_frame_kb);
}

/// Encodes one frame on one encoder and decodes it with that encoder's own
/// decoder: the shape of a session with a single viewer left.
bool encode_single(encoder_slot& slot, const std::vector<uint8_t>& pixels,
                   int width, int height, bool want_keyframe,
                   bool& out_keyframe) {
  std::vector<uint8_t> packet;
  std::string error;
  const std::size_t stride = static_cast<std::size_t>(width) * 4;
  const auto encode_start = steady::now();
  const bool encoded = slot.encoder->encode_stream(
      pixels.data(), stride, width, height, 32, want_keyframe, packet,
      out_keyframe, error);
  slot.encode_ms.push_back(elapsed_ms(encode_start));
  if (!encoded) {
    note(std::string(slot.name) + " encode failed: " + error);
    return false;
  }
  if (packet.empty()) return false;
  ++slot.packets;
  slot.bytes += static_cast<long long>(packet.size());
  if (out_keyframe) ++slot.keyframes;
  return slot.decoder->decode(packet, error) != nullptr;
}

bool run_checks(int width, int height, int frames) {
  encoder_slot vp9;
  vp9.name = "vp9";
  vp9.codec = molink::video_codec::vp9_stream;
  encoder_slot vp8;
  vp8.name = "vp8";
  vp8.codec = molink::video_codec::vp8_stream;
  std::string error;
  if (!vp9.build(2, 4000, error)) {
    std::printf("SKIP: vp9 encoder unavailable: %s\n", error.c_str());
    return true;
  }
  if (!vp8.build(2, 4000, error)) {
    std::printf("SKIP: vp8 encoder unavailable: %s\n", error.c_str());
    return true;
  }

  std::vector<uint8_t> pixels;
  for (int frame = 0; frame < frames; ++frame) {
    paint(pixels, width, height, frame);
    const bool force_vp9_key = frame == 3;
    const frame_result result =
        encode_pair(vp9, vp8, pixels, width, height, frame, force_vp9_key,
                    /*vp8_keyframe=*/false);
    if (!result.ok) {
      expect(false, "both encoders produced a decodable packet");
      return false;
    }
    const box_rect box = box_for(width, height, frame);
    for (const auto& pair :
         {std::make_pair(result.vp9_image, "vp9"),
          std::make_pair(result.vp8_image, "vp8")}) {
      const vpx_image_t* image = pair.first;
      expect(image->d_w == static_cast<unsigned int>(width) &&
                 image->d_h == static_cast<unsigned int>(height),
             "decoded picture has the frame size");
      const int inside = mean_luma(image, box.x + kBoxSize / 4,
                                   box.y + kBoxSize / 4, kBoxSize / 2);
      const int outside = mean_luma(image, 0, 0, 16);
      if (inside < 160 || outside > 90) {
        note(std::string(pair.second) + " frame " + std::to_string(frame) +
             " luma inside=" + std::to_string(inside) + " outside=" +
             std::to_string(outside));
      }
      expect(inside > 160, "the moving box decodes bright");
      expect(outside < 90, "the background decodes dark");
    }
    if (frame == 0) {
      expect(result.vp9_keyframe && result.vp8_keyframe,
             "both streams open on a keyframe");
    }
    if (frame == 3) {
      expect(result.vp9_keyframe &&
                 !result.vp8_keyframe,
             "forcing a keyframe on vp9 leaves vp8 on a delta");
    }
  }

  // One budget change must not disturb the other encoder's reference chain.
  expect(vp9.encoder->set_bitrate(600), "vp9 takes a new budget live");
  expect(vp8.encoder->set_bitrate(4000), "vp8 keeps its own budget");
  for (int frame = frames; frame < frames + 2; ++frame) {
    paint(pixels, width, height, frame);
    const frame_result result =
        encode_pair(vp9, vp8, pixels, width, height, frame, false, false);
    expect(result.ok, "both chains still decode after one budget change");
    if (!result.ok) break;
  }

  // The primary's viewer disconnects. The capture drops the VP9 encoder and
  // promotes the live VP8 one, so the viewer that stayed must keep decoding
  // with no keyframe, no rebuild and no gap in its reference chain.
  vp9.encoder.reset();
  vp9.decoder.reset();
  const int vp8_keyframes_before = vp8.keyframes;
  int promotion_keyframes = 0;
  for (int frame = frames + 2; frame < frames + 8; ++frame) {
    paint(pixels, width, height, frame);
    bool keyframe = false;
    const bool decoded = encode_single(vp8, pixels, width, height,
                                       /*want_keyframe=*/false, keyframe);
    expect(decoded, "the promoted stream decodes on after the primary left");
    if (keyframe) ++promotion_keyframes;
    if (!decoded) break;
  }
  expect(promotion_keyframes == 0,
         "promotion asks for no keyframe from the remaining viewer");
  expect(vp8.keyframes == vp8_keyframes_before,
         "promotion leaves the remaining viewer's chain untouched");

  std::printf("stream pair: %s  vp9 %d packets/%lld B  vp8 %d packets/%lld B  "
              "%d keyframes each\n",
              g_failures == 0 ? "PASS" : "FAIL", vp9.packets, vp9.bytes,
              vp8.packets, vp8.bytes, vp9.keyframes);
  return g_failures == 0;
}

bool run_bench(int width, int height, int frames, int threads) {
  encoder_slot vp9;
  vp9.name = "vp9";
  vp9.codec = molink::video_codec::vp9_stream;
  encoder_slot vp8;
  vp8.name = "vp8";
  vp8.codec = molink::video_codec::vp8_stream;
  std::string error;
  if (!vp9.build(threads, 4000, error) || !vp8.build(threads, 4000, error)) {
    std::printf("bench: %s\n", error.c_str());
    return false;
  }
  std::vector<uint8_t> pixels;
  std::vector<double> pair_ms;
  for (int frame = 0; frame < frames; ++frame) {
    paint(pixels, width, height, frame);
    const auto start = steady::now();
    const frame_result result =
        encode_pair(vp9, vp8, pixels, width, height, frame, frame == 0, false);
    pair_ms.push_back(elapsed_ms(start));
    if (!result.ok) {
      std::printf("bench: frame %d failed\n", frame);
      return false;
    }
  }
  std::vector<double> sorted_pair = pair_ms;
  std::sort(sorted_pair.begin(), sorted_pair.end());
  const double pair_median = median(pair_ms);
  std::printf("%dx%d, %d frames, %d threads each, QP 32, 4000 kbps\n", width,
              height, frames, threads);
  print_slot(vp9);
  print_slot(vp8);
  std::printf("pair encode+decode median %.1f ms  p95 %.1f ms  -> %.1f fps\n",
              pair_median, percentile(sorted_pair, 0.95),
              pair_median > 0 ? 1000.0 / pair_median : 0);
  std::printf("fits 15 fps budget (66.7 ms): %s   fits 30 fps (33.3 ms): %s\n",
              pair_median <= 66.7 ? "yes" : "no",
              pair_median <= 33.3 ? "yes" : "no");
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  int width = 640;
  int height = 360;
  int frames = 8;
  int threads = 2;
  bool bench = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const bool has_value = i + 1 < argc;
    if (arg == "--bench") {
      bench = true;
      width = 1920;
      height = 1080;
      frames = 60;
      threads = 4;
    } else if (arg == "--width" && has_value) {
      width = std::atoi(argv[++i]);
    } else if (arg == "--height" && has_value) {
      height = std::atoi(argv[++i]);
    } else if (arg == "--frames" && has_value) {
      frames = std::atoi(argv[++i]);
    } else if (arg == "--threads" && has_value) {
      threads = std::atoi(argv[++i]);
    } else {
      std::printf(
          "usage: %s [--bench] [--width N] [--height N] [--frames N] "
          "[--threads N]\n",
          argv[0]);
      return 2;
    }
  }
  if (width < 200 || height < 200 || frames < 2) {
    std::printf("stream pair: frame size must be at least 200x200\n");
    return 2;
  }
  const bool ok = bench ? run_bench(width, height, frames, threads)
                        : run_checks(width, height, frames);
  return ok ? 0 : 1;
}

#else

int main() {
  std::printf("SKIP: libvpx is not compiled in\n");
  return 0;
}

#endif
