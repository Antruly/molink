// The 2FA secret and the nonce that seals it are only as good as the bytes
// this helper returns, so the properties that matter are asserted on a real
// kernel read: two fills never repeat, every byte value shows up, odd lengths
// (including the sizes that cross a platform chunk boundary) are honoured, and
// a caller that cannot be served is told so instead of receiving zeros.
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "platform/secure_random.h"

namespace {

int checks = 0;
int failures = 0;

namespace platform = molink::platform;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

std::string fill(std::size_t count) {
  std::string out(count, '\0');
  if (!platform::fill_secure_random(count == 0 ? nullptr : &out[0], count)) {
    return std::string();
  }
  return out;
}

}  // namespace

int main() {
  // The startup log and the test both name the source, so a build that fell
  // back by accident cannot claim the kernel interface.
  {
    const std::string source = platform::secure_random_source();
    const bool known = source == "getrandom" || source == "getentropy" ||
                       source == "rand_s";
    expect(known, "the source names a kernel interface");
#if defined(_WIN32)
    expect(source == "rand_s", "Windows reports rand_s");
#elif defined(__APPLE__)
    expect(source == "getentropy", "macOS reports getentropy");
#else
    expect(source == "getrandom", "Linux reports getrandom");
#endif
  }

  // Two 32-byte secrets must never collide; that is the size the host uses
  // for the sealed 2FA key, and a repeat would mean a shared secret.
  {
    const std::string first = fill(32);
    const std::string second = fill(32);
    expect(first.size() == 32, "a 32-byte fill returns 32 bytes");
    expect(first != second, "two 32-byte fills differ");
    expect(std::memcmp(first.data(), second.data(), 32) != 0,
           "two 32-byte fills differ byte for byte");
    expect(first.find_first_not_of('\0') != std::string::npos,
           "a 32-byte fill is not all zeros");
  }

  // A 4 KiB fill crosses the 256-byte getentropy cap and the Windows
  // four-byte-at-a-time loop, and it is large enough to assert the distribution.
  {
    const std::string block = fill(4096);
    expect(block.size() == 4096, "a 4096-byte fill returns 4096 bytes");
    std::set<unsigned char> seen;
    for (unsigned char byte : block) seen.insert(byte);
    expect(seen.size() == 256, "every byte value appears in 4096 bytes");
    std::size_t longest_run = 1;
    std::size_t run = 1;
    for (std::size_t index = 1; index < block.size(); ++index) {
      run = block[index] == block[index - 1] ? run + 1 : 1;
      if (run > longest_run) longest_run = run;
    }
    expect(longest_run < 8, "no run of eight equal bytes");
  }

  // The lengths the callers actually use, plus the platforms' internal chunk
  // sizes: a short fill or an unset tail would otherwise look random at 32.
  {
    const std::size_t sizes[] = {1, 3, 4, 7, 16, 20, 255, 256, 257, 1023, 1024};
    bool all_exact = true;
    for (const std::size_t size : sizes) {
      const std::string bytes = fill(size);
      if (bytes.size() != size) all_exact = false;
    }
    expect(all_exact, "every requested length returns exactly that many bytes");
  }

  // Many small draws: a generator that repeated a 16-byte block would show up
  // here long before it showed up in a single 32-byte compare.
  {
    std::set<std::string> draws;
    for (int index = 0; index < 128; ++index) draws.insert(fill(16));
    expect(draws.size() == 128, "128 sixteen-byte draws are all distinct");
  }

  // A zero-length fill is a valid no-op and must not write through the buffer
  // the caller passed (which may be a pointer into a length-0 string).
  {
    char sentinel[4] = {'a', 'b', 'c', 'd'};
    expect(platform::fill_secure_random(sentinel, 0),
           "a zero-length fill succeeds");
    expect(std::memcmp(sentinel, "abcd", 4) == 0,
           "a zero-length fill writes nothing");
    expect(platform::fill_secure_random(nullptr, 0),
           "a null buffer with zero length succeeds");
  }

  // A null buffer with a real length is a caller bug; returning true would
  // hide the crash that follows.
  {
    expect(!platform::fill_secure_random(nullptr, 16),
           "a null buffer with a non-zero length fails");
  }

  std::printf("platform_secure_random: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
