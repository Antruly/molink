// Diagnostics: daily file naming, 7-day retention with a fake clock, size
// rotation, tail truncation, redaction, and the asynchronous batch writer.
// No libuvcpp, no network.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "diag_log.h"

namespace {

namespace fs = std::filesystem;

int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

/// Per-call CPU time of the calling thread. Wall time also counts scheduler
/// preemption: four producers on a loaded two-core CI runner spend hundreds
/// of microseconds off-CPU per call even though log() itself never blocks.
/// The contract under test is "the caller does no file I/O", so measure what
/// the call costs the thread. Returns -1 when the platform has no thread clock.
int64_t thread_cpu_ns() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
  }
#endif
  return -1;
}

/// p-th percentile (0..100) of an already-sorted non-empty sample vector.
int64_t percentile(const std::vector<int64_t>& sorted, int p) {
  return sorted[static_cast<std::size_t>(p) * sorted.size() / 100];
}

/// A fresh empty directory per test.
fs::path make_temp_dir(const char* label) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = fs::temp_directory_path() /
                       (std::string("molink-diag-") + label + "-" +
                        std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

std::size_t file_count(const fs::path& dir, const std::string& prefix) {
  std::size_t count = 0;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (it->path().filename().string().rfind(prefix, 0) == 0) ++count;
  }
  return count;
}

/// Local noon today, in epoch ms. Keeps the day arithmetic away from a
/// midnight/DST boundary.
int64_t today_noon_ms() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#if defined(_WIN32)
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  local.tm_hour = 12;
  local.tm_min = 0;
  local.tm_sec = 0;
  return static_cast<int64_t>(std::mktime(&local)) * 1000;
}

constexpr int64_t kDayMs = 24 * 60 * 60 * 1000ll;

void test_daily_file_name() {
  const int64_t noon = today_noon_ms();
  const std::string name = molink::diag_log::file_name_for_day(noon);
  expect(name.size() == std::string("molink-YYYYMMDD.log").size(),
         "file name has the molink-YYYYMMDD.log shape");
  expect(name.rfind("molink-", 0) == 0, "file name starts with molink-");
  expect(name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0,
         "file name ends in .log");
}

void test_rotation_and_retention() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("retention");
  // 80-byte cap so the second line rolls the file.
  molink::diag_log log(dir.string(), true, 7, 80,
                       [&now] { return now; }, 100);
  log.log(molink::diag_level::info, "first", "alpha");
  log.log(molink::diag_level::info, "second", "beta");
  log.log(molink::diag_level::info, "third", "gamma");
  log.flush();
  expect(file_count(dir, "molink-") >= 2,
         "an oversized day rolls over into .1");

  // One file per day, eight days back, then clean up against "today".
  for (int days = 8; days >= 1; --days) {
    now = noon - static_cast<int64_t>(days) * kDayMs;
    log.log(molink::diag_level::info, "old", "day " + std::to_string(days));
  }
  log.flush();
  now = noon;
  const std::size_t removed = log.cleanup_old_files();
  expect(removed >= 1, "files older than seven days are removed");
  const std::string day8 = molink::diag_log::file_name_for_day(noon - 8 * kDayMs);
  expect(!fs::exists(dir / day8), "the eight-day-old file is gone");
  const std::string day6 = molink::diag_log::file_name_for_day(noon - 6 * kDayMs);
  expect(fs::exists(dir / day6), "the six-day-old file is kept");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_default_32_mib_roll() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("32mib");
  // The production default: a day file may not grow past 32 MiB.
  molink::diag_log log(dir.string(), true, 7, 32ull * 1024 * 1024,
                       [&now] { return now; }, 50, molink::diag_level::info,
                       /*queue_lines=*/20000);
  // A message is capped at 1000 characters, so fill the line with ordinary
  // fields as well: ~4.6 KiB per line, ~41 MiB total.
  std::vector<molink::diag_field> fields;
  for (int i = 0; i < 12; ++i) {
    fields.push_back({"f" + std::to_string(i), std::string(300, 'y')});
  }
  const std::string payload(900, 'z');
  for (int i = 0; i < 9000; ++i) {
    log.log(molink::diag_level::info, "bulk", payload, fields);
  }
  log.flush();
  const std::string name = molink::diag_log::file_name_for_day(noon);
  std::error_code ec;
  const auto base_size = fs::file_size(dir / name, ec);
  expect(!ec && base_size <= 32ull * 1024 * 1024,
         "the active day file stays within 32 MiB");
  expect(fs::exists(dir / (name + ".1")),
         "the rolled-over 32 MiB file is kept as .1");
  fs::remove_all(dir, ec);
}

void test_tail_limits_and_truncation() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("tail");
  molink::diag_log log(dir.string(), true, 7, 8ull * 1024 * 1024,
                       [&now] { return now; }, 50);
  std::string payload(1000, 'x');
  for (int i = 0; i < 300; ++i) {
    log.log(molink::diag_level::info, "filler",
            "line " + std::to_string(i) + " " + payload);
  }
  log.flush();
  const std::string tail = log.tail(500);
  expect(tail.size() <= 256ull * 1024 + 64,
         "tail stays within the 256 KiB budget");
  expect(tail.rfind("[truncated to 256 KiB]", 0) == 0,
         "a truncated tail says so");
  expect(contains(tail, "line 299"), "the newest line survives truncation");
  expect(!contains(tail, "line 0 "), "the oldest line is dropped first");

  const std::string two = log.tail(2);
  const std::size_t first = two.find('\n');
  expect(first != std::string::npos &&
             two.find('\n', first + 1) == std::string::npos,
         "tail(2) returns exactly two lines");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_redaction() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("redact");
  molink::diag_log log(dir.string(), true, 7, 1024 * 1024,
                       [&now] { return now; }, 50);
  log.log(molink::diag_level::warn, "auth.test",
          "token=SECRET123456 hex=0123456789abcdef0123456789abcdef "
          "code=ABC-DEF-GHI",
          {{"token", "SECRETVALUE"},
           {"session", "RESUMETOKEN"},
           {"verification_code", "ZZZ-ZZZ-ZZZ"},
           {"peer", "192.0.2.10"},
           {"clip_text", "the clipboard body must never be written"},
           {"name", "report.txt"}});
  const std::string text = log.tail(20);
  expect(!contains(text, "SECRET123456"), "a labelled message token is masked");
  expect(!contains(text, "0123456789abcdef0123456789abcdef"),
         "a raw 32-hex session token is masked");
  expect(!contains(text, "ABC-DEF-GHI"), "a verification code shape is masked");
  expect(!contains(text, "SECRETVALUE"), "a token field is masked");
  expect(!contains(text, "RESUMETOKEN"), "a session field is masked");
  expect(!contains(text, "ZZZ-ZZZ-ZZZ"), "a code field is masked");
  expect(!contains(text, "clipboard body"),
         "clipboard text fields are masked");
  expect(contains(text, "192.0.2.10"), "the peer address is still useful");
  expect(contains(text, "report.txt"), "a file name is kept out of the test way");
  log.log(molink::diag_level::warn, "input.rejected",
          "unknown key code: MetaLeft");
  const std::string input = log.tail(20);
  expect(contains(input, "unknown key code: MetaLeft"),
         "a rejected key keeps the key name that makes it actionable");
  // A sentence about a desktop session is not a session token: the startup
  // note has to keep the portal name it exists to report.
  log.log(molink::diag_level::info, "display.wayland",
          "Wayland session uses xdg-desktop-portal for capture and input.");
  const std::string session_note = log.tail(20);
  expect(contains(session_note, "xdg-desktop-portal"),
         "a session sentence keeps its portal name");
  // app.exit's numeric process code is not a verification code: the exit
  // trace is useless if it is redacted to code=***.
  log.log(molink::diag_level::info, "app.exit", std::string(),
          {{"reason", "signal"}, {"code", "15"}});
  const std::string exit = log.tail(20);
  expect(contains(exit, "app.exit reason=signal code=15"),
         "app.exit keeps its numeric code");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_disabled_never_writes() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("disabled");
  const fs::path target = dir / "logs";
  molink::diag_log log(target.string(), false, 7, 1024,
                       [&now] { return now; }, 50);
  log.log(molink::diag_level::info, "quiet", "no file");
  expect(!fs::exists(target), "disabled logging does not create the directory");
  expect(contains(log.tail(10), "no file"),
         "the in-memory ring still answers a tail");

  log.set_enabled(true);
  log.log(molink::diag_level::info, "loud", "file now");
  log.flush();
  expect(fs::exists(target), "enabling creates the directory on demand");
  expect(contains(log.tail(10), "file now"), "the enabled line is readable");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_level_filter() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("levels");
  molink::diag_log log(dir.string(), true, 7, 1024 * 1024,
                       [&now] { return now; }, 50, molink::diag_level::info);
  log.log(molink::diag_level::debug, "per.frame", "hidden");
  log.log(molink::diag_level::info, "summary", "shown");
  expect(contains(log.tail(10), "summary"), "info is written at the default");
  expect(!contains(log.tail(10), "per.frame"),
         "debug is filtered at the default level");
  expect(!log.would_log(molink::diag_level::debug),
         "would_log agrees with the filter");
  expect(log.would_log(molink::diag_level::warn),
         "warn is above the minimum");

  log.set_min_level(molink::diag_level::debug);
  log.log(molink::diag_level::debug, "per.frame", "visible");
  expect(contains(log.tail(10), "per.frame"), "debug is written when enabled");
  expect(log.min_level() == molink::diag_level::debug,
         "the level reports back");

  molink::diag_level parsed = molink::diag_level::error;
  expect(molink::diag_level_from_name("DEBUG", parsed) &&
             parsed == molink::diag_level::debug,
         "level names parse case-insensitively");
  expect(!molink::diag_level_from_name("verbose", parsed),
         "an unknown level name is rejected");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_info() {
  const int64_t noon = today_noon_ms();
  int64_t now = noon;
  const fs::path dir = make_temp_dir("info");
  molink::diag_log log(dir.string(), true, 7, 1024 * 1024,
                       [&now] { return now; }, 50);
  log.log(molink::diag_level::info, "hello", "world");
  log.flush();
  const auto info = log.describe();
  expect(info.enabled, "info reports the recording switch");
  expect(info.retention_days == 7, "info reports the retention window");
  expect(info.directory == dir.string(), "info reports the directory");
  expect(info.current_bytes > 0, "info reports the current file size");
  std::error_code ec;
  fs::remove_all(dir, ec);
}

/// Four concurrent producers, 25 000 lines each. The queue is generously
/// sized so nothing is dropped: after stop() the file must hold exactly
/// 100 000 complete, non-interleaved lines, and the enqueue call itself must
/// stay in the microsecond range (the old implementation opened, flushed and
/// closed the file on every line, under the shared mutex).
void test_async_batch_write() {
  const fs::path dir = make_temp_dir("async");
  constexpr int kThreads = 4;
  constexpr int kPerThread = 25000;
  constexpr int kTotal = kThreads * kPerThread;
  molink::diag_log log(dir.string(), true, 7, 64ull * 1024 * 1024, {},
                       /*ring_lines=*/256, molink::diag_level::info,
                       /*queue_lines=*/kTotal + 1);

  std::vector<std::vector<int64_t>> wall_samples(kThreads);
  std::vector<std::vector<int64_t>> cpu_samples(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&log, &wall_samples, &cpu_samples, t] {
      wall_samples[t].reserve(kPerThread);
      cpu_samples[t].reserve(kPerThread);
      for (int i = 0; i < kPerThread; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        const int64_t cpu_begin = thread_cpu_ns();
        log.log(molink::diag_level::info, "stress", "async",
                {{"t", std::to_string(t)}, {"i", std::to_string(i)}});
        const int64_t cpu_end = thread_cpu_ns();
        wall_samples[t].push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - begin)
                .count());
        if (cpu_begin >= 0 && cpu_end >= 0) {
          cpu_samples[t].push_back(cpu_end - cpu_begin);
        }
      }
    });
  }
  for (std::thread& worker : workers) worker.join();
  log.stop();

  const molink::diag_log::stats stats = log.metrics();
  expect(stats.lines == static_cast<uint64_t>(kTotal),
         "every log() call is counted");
  expect(stats.dropped == 0, "a queue larger than the burst drops nothing");
  expect(stats.pending == 0, "stop() drains the queue");

  // Read whichever day file the logger created.
  std::vector<std::string> lines;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    const std::string name = it->path().filename().string();
    if (name.rfind("molink-", 0) != 0) continue;
    std::ifstream in(it->path(), std::ios::binary);
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
  }

  // Parse `... INFO stress t=<t> i=<i> :: async` and mark every pair seen.
  const std::string marker = " INFO stress t=";
  std::vector<char> seen(static_cast<std::size_t>(kTotal), 0);
  int invalid = 0;
  int duplicates = 0;
  for (const std::string& line : lines) {
    if (line.empty() || line[0] < '0' || line[0] > '9') {
      ++invalid;
      continue;
    }
    const std::size_t at = line.find(marker);
    if (at == std::string::npos) {
      ++invalid;
      continue;
    }
    std::size_t pos = at + marker.size();
    std::size_t t = 0;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
      t = t * 10 + static_cast<std::size_t>(line[pos] - '0');
      ++pos;
    }
    if (line.compare(pos, 3, " i=") != 0) {
      ++invalid;
      continue;
    }
    pos += 3;
    std::size_t i = 0;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
      i = i * 10 + static_cast<std::size_t>(line[pos] - '0');
      ++pos;
    }
    if (line.compare(pos, std::string::npos, " :: async") != 0) {
      ++invalid;
      continue;
    }
    if (t >= static_cast<std::size_t>(kThreads) ||
        i >= static_cast<std::size_t>(kPerThread)) {
      ++invalid;
      continue;
    }
    char& slot = seen[t * kPerThread + i];
    if (slot != 0) {
      ++duplicates;
    } else {
      slot = 1;
    }
  }
  std::size_t missing = 0;
  for (char slot : seen) {
    if (slot == 0) ++missing;
  }
  expect(lines.size() == static_cast<std::size_t>(kTotal),
         "the file holds exactly one line per log() call");
  expect(invalid == 0, "every line has a complete, well-formed shape");
  expect(duplicates == 0, "no line was written twice");
  expect(missing == 0, "no producer line was lost");

  // Merge the per-call samples. Wall time is reported for context; the
  // assertion uses CPU time so a loaded runner's preemption cannot fail a
  // call that did no file I/O.
  std::vector<int64_t> wall;
  std::vector<int64_t> cpu;
  wall.reserve(static_cast<std::size_t>(kTotal));
  cpu.reserve(static_cast<std::size_t>(kTotal));
  for (const std::vector<int64_t>& thread_samples : wall_samples) {
    wall.insert(wall.end(), thread_samples.begin(), thread_samples.end());
  }
  for (const std::vector<int64_t>& thread_samples : cpu_samples) {
    cpu.insert(cpu.end(), thread_samples.begin(), thread_samples.end());
  }
  std::sort(wall.begin(), wall.end());
  std::sort(cpu.begin(), cpu.end());
  const double wall_p50 = static_cast<double>(percentile(wall, 50)) / 1000.0;
  const double wall_p99 = static_cast<double>(percentile(wall, 99)) / 1000.0;
  const double wall_max =
      static_cast<double>(wall.back()) / 1000.0;
  if (!cpu.empty()) {
    std::printf(
        "async log: %d lines, wall p50=%.1fus p99=%.1fus max=%.1fus, "
        "cpu p50=%.1fus p99=%.1fus, last flush=%.2fms\n",
        kTotal, wall_p50, wall_p99, wall_max,
        static_cast<double>(percentile(cpu, 50)) / 1000.0,
        static_cast<double>(percentile(cpu, 99)) / 1000.0, stats.flush_ms);
    // The point of the assertion is "log() no longer does file I/O": a
    // synchronous open/write/flush/close costs milliseconds. Two-core CI
    // runners occasionally schedule the writer and four producers on one core,
    // so the bound is deliberately loose -- 1ms is still far below the
    // synchronous path this test guards against.
    expect(percentile(cpu, 99) < 1000000,
           "p99 log() CPU time is under 1ms");
  } else {
    std::printf(
        "async log: %d lines, wall p50=%.1fus p99=%.1fus max=%.1fus, "
        "cpu unavailable, last flush=%.2fms\n",
        kTotal, wall_p50, wall_p99, wall_max, stats.flush_ms);
    expect(percentile(wall, 99) < 5000000,
           "p99 log() wall time is under 5ms (no thread clock)");
  }

  std::error_code remove_ec;
  fs::remove_all(dir, remove_ec);
}

}  // namespace

int main() {
  test_daily_file_name();
  test_rotation_and_retention();
  test_default_32_mib_roll();
  test_tail_limits_and_truncation();
  test_redaction();
  test_disabled_never_writes();
  test_level_filter();
  test_info();
  test_async_batch_write();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
