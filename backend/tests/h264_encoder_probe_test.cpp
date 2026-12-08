// The H.264 encoder choice is pure ordering policy: the platform probe finds
// backends, and this decides which one a Linux host tries first. No GPU or
// encoder library is needed to exercise it.
#include <cstdio>
#include <string>
#include <vector>

#include "capture/h264_encoder_probe.h"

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

molink::video_encoder_backend backend(const std::string& id, bool h264,
                                      bool available = true) {
  molink::video_encoder_backend out;
  out.id = id;
  out.name = id;
  out.h264_stream = h264;
  out.available = available;
  return out;
}

std::vector<std::string> ids(const std::vector<molink::video_encoder_backend>& b) {
  std::vector<std::string> out;
  for (const auto& entry : b) out.push_back(entry.id);
  return out;
}

void test_software_only() {
  // The fallback always works; a host without any GPU still gets one choice.
  const auto chosen = molink::probe_h264_encoders({backend("cpu-h264", true)});
  expect(ids(chosen) == std::vector<std::string>{"cpu-h264"},
         "software-only input keeps the software encoder");
}

void test_software_and_vaapi() {
  // VAAPI is hardware and outranks the CPU even when the platform lists the
  // CPU first.
  const auto chosen = molink::probe_h264_encoders(
      {backend("cpu-h264", true), backend("gpu-vaapi", true)});
  expect(ids(chosen) ==
             (std::vector<std::string>{"gpu-vaapi", "cpu-h264"}),
         "VAAPI is chosen before software");
}

void test_all_three() {
  // Whatever order the platform reports, the ladder is NVENC -> VAAPI -> software.
  const auto chosen = molink::probe_h264_encoders(
      {backend("cpu-h264", true), backend("gpu-vaapi", true),
       backend("gpu-nvenc", true)});
  expect(ids(chosen) == (std::vector<std::string>{"gpu-nvenc", "gpu-vaapi",
                                                  "cpu-h264"}),
         "all three are ordered NVENC -> VAAPI -> software");
  expect(chosen.size() == 3, "all three encoders are kept");
}

void test_unusable_entries_are_dropped() {
  const auto chosen = molink::probe_h264_encoders({
      backend("gpu-nvenc", /*h264=*/false),          // AV1-only GPU
      backend("gpu-vaapi", /*h264=*/true, false),    // driver did not start
      backend("cpu-vp9", /*h264=*/false),            // different codec
      backend("cpu-h264", true),
  });
  expect(ids(chosen) == std::vector<std::string>{"cpu-h264"},
         "only available H.264 backends are candidates");

  expect(molink::probe_h264_encoders({}).empty(),
         "an empty probe stays empty");
}

void test_stable_within_a_tier() {
  // Two entries in the same tier keep the platform's order: a second VAAPI
  // device must not jump ahead of the one the platform listed first. Same-id
  // backends are distinguished by name here.
  auto second = backend("gpu-vaapi", true);
  second.name = "GPU · VAAPI (device 1)";
  auto third = backend("gpu-vaapi", true);
  third.name = "GPU · VAAPI (device 0)";
  const auto chosen = molink::probe_h264_encoders(
      {second, backend("gpu-nvenc", true), third});
  expect(chosen.size() == 3, "all equally-ranked entries survive");
  expect(chosen[0].id == "gpu-nvenc", "NVENC sorts ahead of VAAPI");
  expect(chosen[1].name == "GPU · VAAPI (device 1)" &&
             chosen[2].name == "GPU · VAAPI (device 0)",
         "same-tier entries keep their input order");
}

void test_tier_mapping() {
  using molink::h264_encoder_tier;
  expect(molink::h264_encoder_tier_for("gpu-nvenc") == h264_encoder_tier::nvenc,
         "gpu-nvenc maps to NVENC");
  expect(molink::h264_encoder_tier_for("gpu-vaapi") == h264_encoder_tier::vaapi,
         "gpu-vaapi maps to VAAPI");
  expect(molink::h264_encoder_tier_for("cpu-h264") ==
             h264_encoder_tier::software,
         "an unknown id is the software fallback");
}

}  // namespace

int main() {
  test_software_only();
  test_software_and_vaapi();
  test_all_three();
  test_unusable_entries_are_dropped();
  test_stable_within_a_tier();
  test_tier_mapping();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
