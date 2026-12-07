// UTC → epoch conversion used by the diagnostic log (forced offsets, day
// boundaries) and by the directory client (`Retry-After` HTTP dates): the
// fields must be read as UTC on every platform, and the DST flag must not
// change the answer.
#include <cstdio>
#include <cstring>
#include <ctime>

#include "platform/time_convert.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_time(std::time_t actual, long long wanted, const char* what) {
  ++checks;
  if (static_cast<long long>(actual) == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got %lld, wanted %lld)\n", what,
               static_cast<long long>(actual), wanted);
}

std::tm fields(int year, int month, int day, int hour, int minute, int second,
               int isdst) {
  std::tm out{};
  out.tm_year = year - 1900;
  out.tm_mon = month - 1;
  out.tm_mday = day;
  out.tm_hour = hour;
  out.tm_min = minute;
  out.tm_sec = second;
  out.tm_isdst = isdst;
  return out;
}

}  // namespace

int main() {
  const long long kEpoch2024_03_01 = 1709251200;
  const long long kEpoch2026_12_07 = 1796601600;

  std::tm epoch = fields(1970, 1, 1, 0, 0, 0, 0);
  expect_time(molink::platform::utc_time(&epoch), 0,
              "1970-01-01T00:00:00Z is the epoch");

  std::tm march = fields(2024, 3, 1, 0, 0, 0, 0);
  expect_time(molink::platform::utc_time(&march), kEpoch2024_03_01,
              "2024-03-01T00:00:00Z");

  std::tm december = fields(2026, 12, 7, 0, 0, 0, 0);
  expect_time(molink::platform::utc_time(&december), kEpoch2026_12_07,
              "2026-12-07T00:00:00Z");

  // Exactly one second before the epoch; a signed time_t must keep the sign.
  std::tm before = fields(1969, 12, 31, 23, 59, 59, 0);
  expect_time(molink::platform::utc_time(&before), -1,
              "1969-12-31T23:59:59Z is one second before the epoch");

  // The DST flag is a local-time concept; reading fields as UTC ignores it.
  std::tm dst_on = fields(2024, 3, 1, 0, 0, 0, 1);
  std::tm dst_off = fields(2024, 3, 1, 0, 0, 0, 0);
  std::tm dst_unknown = fields(2024, 3, 1, 0, 0, 0, -1);
  expect_time(molink::platform::utc_time(&dst_on), kEpoch2024_03_01,
              "tm_isdst=1 does not shift a UTC reading");
  expect_time(molink::platform::utc_time(&dst_off), kEpoch2024_03_01,
              "tm_isdst=0 does not shift a UTC reading");
  expect_time(molink::platform::utc_time(&dst_unknown), kEpoch2024_03_01,
              "tm_isdst=-1 does not shift a UTC reading");

  // Round trip: the epoch back into UTC fields must give the input again.
  const std::time_t seconds = static_cast<std::time_t>(kEpoch2026_12_07);
  std::tm back{};
#if defined(_WIN32)
  expect(gmtime_s(&back, &seconds) == 0, "gmtime_s round trip succeeds");
#else
  expect(gmtime_r(&seconds, &back) != nullptr, "gmtime_r round trip succeeds");
#endif
  std::tm again = back;
  expect_time(molink::platform::utc_time(&again), kEpoch2026_12_07,
              "UTC fields converted back reproduce the instant");
  expect(back.tm_year == 126 && back.tm_mon == 11 && back.tm_mday == 7 &&
             back.tm_hour == 0 && back.tm_min == 0 && back.tm_sec == 0,
         "the instant decodes to 2026-12-07T00:00:00");

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
