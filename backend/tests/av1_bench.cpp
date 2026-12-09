// How much a CPU-only host pays for full-screen AV1.
//
// The stream policy keeps AV1 off a live desktop unless the host has a
// hardware AV1 encoder, and the tile fallback exists precisely because a CPU
// encoder can miss the frame budget on large screens. This benchmark gives
// that decision real numbers on the machine in front of you: milliseconds per
// full-screen frame, resulting frames per second, and the bitrate the encoder
// produces for screen content.
//
//   cmake --build build --target molink-av1-bench
//   ./build/molink-av1-bench                    # 1920x1080, 20 frames
//   ./build/molink-av1-bench --width 1280 --height 720 --frames 40
//
// It is deliberately outside `ctest`: wall-clock numbers on a shared CI
// runner say nothing about a user's desktop, and a timing assertion here would
// only flake.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "capture/av1_encoder.h"

namespace {

using steady = std::chrono::steady_clock;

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

// Desktop-ish content: three panels, a text strip with fine edges, and a band
// that moves with `frame` so the encoder sees a real change instead of a
// static screen it could code away to nothing.
std::vector<uint8_t> make_screen(int width, int height, int frame) {
  std::vector<uint8_t> px(static_cast<std::size_t>(width) * height * 4);
  const int band = (frame * 37) % (height + 120) - 60;
  for (int y = 0; y < height; ++y) {
    uint8_t* row = px.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x) {
      uint8_t* p = row + static_cast<std::size_t>(x) * 4;
      const int panel = ((x * 3 / width) + (y * 2 / height)) % 3;
      int b = 40 + panel * 55;
      int g = 60 + panel * 40;
      int r = 90 + panel * 30;
      // Text-like stripes: alternating dark/light every 3 rows inside one
      // third of the screen, which is what tiles normally carry.
      if (y > height / 3 && y < height / 3 + height / 6 && ((x / 3 + y) % 5) == 0) {
        b = g = r = 235;
      }
      const int dy = y - band;
      if (dy >= 0 && dy < 80 && (dy / 4) % 2 == 0) {
        b = 200;
        g = 150 + ((x * 7) % 40);
        r = 60;
      }
      p[0] = static_cast<uint8_t>(b);
      p[1] = static_cast<uint8_t>(g);
      p[2] = static_cast<uint8_t>(r);
      p[3] = 255;
    }
  }
  return px;
}

struct run_stats {
  bool ok = true;
  std::string error;
  double median_ms = 0;
  double mean_ms = 0;
  double bytes_per_frame = 0;
  int packets = 0;
  int frames = 0;
};

std::string fixed(double value, int digits = 1) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.*f", digits, value);
  return buf;
}

// Full-screen low-delay stream: what a viewer actually receives when AV1 is
// selected for the session.
run_stats run_stream(int width, int height, int frames, int qp,
                     const std::string& speed, int budget_kbps = 0) {
  run_stats stats;
  molink::av1_encoder_config config;
  config.speed = speed;
  config.max_bitrate_kbps = budget_kbps;
  std::string error;
  auto encoder = molink::make_av1_stream_encoder(config, &error);
  if (encoder == nullptr) {
    stats.ok = false;
    stats.error = error;
    return stats;
  }
  const std::size_t stride = static_cast<std::size_t>(width) * 4;
  std::vector<double> samples;
  long long bytes = 0;
  for (int frame = 0; frame < frames; ++frame) {
    const auto pixels = make_screen(width, height, frame);
    std::vector<uint8_t> packet;
    bool keyframe = false;
    const auto start = steady::now();
    const bool encoded = encoder->encode_stream(
        pixels.data(), stride, width, height, qp, frame == 0, packet, keyframe,
        error);
    const double ms = elapsed_ms(start);
    if (!encoded) {
      stats.ok = false;
      stats.error = error;
      return stats;
    }
    samples.push_back(ms);
    if (!packet.empty()) {
      ++stats.packets;
      bytes += static_cast<long long>(packet.size());
    }
  }
  stats.frames = frames;
  stats.median_ms = median(samples);
  double total = 0;
  for (double ms : samples) total += ms;
  stats.mean_ms = frames > 0 ? total / frames : 0;
  stats.bytes_per_frame = stats.packets > 0 ? double(bytes) / stats.packets : 0;
  return stats;
}

// One rectangle patch: the AV1 path the tile pipeline uses for large changes.
// `shapes` > 1 rotates the rectangle width through that many sizes, which is
// what a real capture does (each merged dirty rect has its own size). The
// encoder keeps a small pool of initialised instances keyed by padded size, so
// a handful of shapes stay warm while a long rotation falls out of the pool.
run_stats run_intra(int width, int height, int frames, int qp,
                    const std::string& speed, int shapes = 1) {
  run_stats stats;
  molink::av1_encoder_config config;
  config.speed = speed;
  std::string error;
  auto encoder = molink::make_av1_encoder(config, &error);
  if (encoder == nullptr) {
    stats.ok = false;
    stats.error = error;
    return stats;
  }
  const std::size_t stride = static_cast<std::size_t>(width) * 4;
  std::vector<double> samples;
  long long bytes = 0;
  for (int frame = 0; frame < frames; ++frame) {
    const auto pixels = make_screen(width, height, frame);
    std::vector<uint8_t> packet;
    const int shape = shapes > 1 ? frame % shapes : 0;
    const int w = std::max(64, width * (shapes - shape) / shapes);
    const auto start = steady::now();
    const bool encoded = encoder->encode_intra(pixels.data(), stride, w,
                                               height, qp, packet, error);
    const double ms = elapsed_ms(start);
    if (!encoded) {
      stats.ok = false;
      stats.error = error;
      return stats;
    }
    samples.push_back(ms);
    if (!packet.empty()) {
      ++stats.packets;
      bytes += static_cast<long long>(packet.size());
    }
  }
  stats.frames = frames;
  stats.median_ms = median(samples);
  double total = 0;
  for (double ms : samples) total += ms;
  stats.mean_ms = frames > 0 ? total / frames : 0;
  stats.bytes_per_frame = stats.packets > 0 ? double(bytes) / stats.packets : 0;
  return stats;
}

void print_row(const char* mode, const char* speed, const run_stats& stats,
               int width, int height, int threads) {
  if (!stats.ok) {
    std::printf("%-7s %-9s failed: %s\n", mode, speed, stats.error.c_str());
    return;
  }
  const double fps = stats.median_ms > 0 ? 1000.0 / stats.median_ms : 0;
  // The auto gate (av1_speed.h) uses the same numbers: is this encode inside
  // 60% of the frame at 15 and 30 fps? That is the decision a host makes when
  // it decides whether CPU AV1 may seed the codec ladder.
  molink::av1_speed_sample sample;
  sample.measured = true;
  sample.median_ms = stats.median_ms;
  sample.width = width;
  sample.height = height;
  sample.threads = threads;
  const bool fits15 = molink::av1_cpu_fast_enough(sample, 15);
  const bool fits30 = molink::av1_cpu_fast_enough(sample, 30);
  std::printf("%-7s %-9s %6.1f ms  %6.2f fps  %8.1f KB/frame  auto:15=%s 30=%s\n",
              mode, speed, stats.median_ms, fps, stats.bytes_per_frame / 1024.0,
              fits15 ? "yes" : "no", fits30 ? "yes" : "no");
}

int parse_int(int argc, char** argv, const char* name, int fallback) {
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], name) == 0) return std::atoi(argv[i + 1]);
  }
  return fallback;
}

}  // namespace

int main(int argc, char** argv) {
  const int width = parse_int(argc, argv, "--width", 1920);
  const int height = parse_int(argc, argv, "--height", 1080);
  const int frames = parse_int(argc, argv, "--frames", 20);
  const int qp = parse_int(argc, argv, "--qp", 32);
  const int budget = parse_int(argc, argv, "--kbps", 3000);
  if (width < 64 || height < 64 || frames < 2) {
    std::fprintf(stderr, "usage: %s [--width W] [--height H] [--frames N] "
                         "[--qp Q] [--kbps K]\n", argv[0]);
    return 2;
  }
  if (!molink::av1_encode_available()) {
    std::fprintf(stderr, "this build has no SVT-AV1 encoder\n");
    return 1;
  }

  const unsigned cores = std::thread::hardware_concurrency();
  const int threads = molink::av1_threads_for(0);
  std::printf("av1 bench: %dx%d, %d frames, qp %d, %u logical cores, "
              "threads %d\n", width, height, frames, qp, cores, threads);

  bool all_ok = true;
  for (const char* speed : {"fast", "balanced", "quality"}) {
    const run_stats stream = run_stream(width, height, frames, qp, speed);
    print_row("stream", speed, stream, width, height, threads);
    all_ok = all_ok && stream.ok;
  }
  // A quality preset caps the stream at a bitrate; rate control costs extra.
  for (const char* speed : {"fast", "balanced", "quality"}) {
    const run_stats stream = run_stream(width, height, frames, qp, speed,
                                        budget);
    print_row("stream*", speed, stream, width, height, threads);
    all_ok = all_ok && stream.ok;
  }
  // A patch is a rectangle, not the whole screen: 1280x720 is the size a
  // 1080p frame produces when a large window moves.
  const int patch_h = (std::min)(height, 720);
  const int patch_w = (std::min)(width, 1280);
  for (const char* speed : {"fast", "balanced", "quality"}) {
    const run_stats patch = run_intra(patch_w, patch_h, frames, qp, speed);
    print_row("patch", speed, patch, patch_w, patch_h, threads);
    all_ok = all_ok && patch.ok;
  }
  // Same rectangle, but its width changes every frame: a real capture hands
  // the encoder a differently shaped rect almost every time. Two shapes fit
  // the pool; six do not, and the row below shows what the eviction costs.
  for (const char* speed : {"fast", "balanced", "quality"}) {
    const run_stats churn = run_intra(patch_w, patch_h, frames, qp, speed, 2);
    print_row("patch+", speed, churn, patch_w, patch_h, threads);
    all_ok = all_ok && churn.ok;
  }
  for (const char* speed : {"fast", "balanced", "quality"}) {
    const run_stats churn = run_intra(patch_w, patch_h, frames, qp, speed, 6);
    print_row("patch~", speed, churn, patch_w, patch_h, threads);
    all_ok = all_ok && churn.ok;
  }
  return all_ok ? 0 : 1;
}
