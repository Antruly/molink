#pragma once

namespace molink {

/// One measured cost of encoding a full-screen frame with the CPU AV1
/// encoder, taken on the host that will actually stream.
///
/// The capture used to assume that a CPU AV1 encoder can never hold a live
/// desktop and only ever ranked AV1 first on a host with a hardware encoder.
/// That is a guess about someone else's machine; `molink-av1-bench` shows a
/// current SVT-AV1 encoding 1080p in ~11 ms on a desktop CPU, which is well
/// inside a 30 fps frame. The gate below turns the guess into a measurement:
/// the host times one encode once and AV1 becomes an auto candidate only when
/// that number leaves room for the rest of the pipeline.
struct av1_speed_sample {
  /// False when this build has no CPU AV1 encoder, the measurement failed, or
  /// it never ran. An untaken sample is not evidence of speed.
  bool measured = false;
  /// Median milliseconds for one full-screen frame at `width` x `height`.
  double median_ms = 0;
  int width = 0;
  int height = 0;
  /// AV1 threads the measurement used (the host setting).
  int threads = 0;
};

/// Share of the frame budget a CPU AV1 encode may take before it is called
/// too slow. The capture, the tile path and the transport run on the same
/// cores, so an encoder that eats the whole budget at an idle moment still
/// misses it under load.
inline constexpr double kAv1CpuBudgetShare = 0.6;

/// Whether a measured CPU AV1 encode is fast enough to seed the auto codec
/// ladder at `target_fps`.
///
/// A host with a hardware AV1 encoder does not consult this: NVENC frames are
/// far below any budget this gate would reject. A host without one is judged
/// by what it measured, so a fast desktop keeps AV1 and a small laptop (or a
/// machine that was busy while it was measured) stays on VP9 and tiles.
inline bool av1_cpu_fast_enough(const av1_speed_sample& sample,
                                int target_fps) {
  if (!sample.measured || sample.median_ms <= 0 || target_fps <= 0) {
    return false;
  }
  const double budget_ms = 1000.0 / static_cast<double>(target_fps);
  return sample.median_ms <= budget_ms * kAv1CpuBudgetShare;
}

}  // namespace molink
