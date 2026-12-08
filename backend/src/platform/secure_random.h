#pragma once

// Operating-system random bytes for anything that must not be guessable: the
// 2FA secret, the nonce that seals it at rest, and the pairing material around
// them. Every platform has had a kernel CSPRNG for years, so the rule is one
// source per platform and no user-space substitute on the normal path:
//
//   * Windows: rand_s(), the documented cryptographically secure generator in
//     the CRT. It calls RtlGenRandom, so it needs no extra import library.
//   * macOS / iOS: getentropy(), which is the raw kernel interface and never
//     blocks once the pool is seeded.
//   * Linux: getrandom(), which reads the same pool as /dev/urandom but cannot
//     be redirected by a replaced file descriptor (chroot, fd exhaustion,
//     LD_PRELOAD on fopen). /dev/urandom stays as the fallback for the rare
//     kernel that predates the syscall.
//
// The headers are inline for the same reason as private_file.h: callers and
// the small test targets that link one of them must get identical behaviour
// without adding a source file or a link dependency.

#include <cstddef>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// rand_s is only declared when this is defined before <stdlib.h>.
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#include <stdlib.h>
#elif defined(__APPLE__)
#include <sys/random.h>
#else
#include <errno.h>
#include <sys/random.h>
#endif

namespace molink::platform {

namespace secure_random_detail {

/// How many times a single fill retries a short or interrupted read. A
/// wedged kernel is a bug worth surfacing, not worth spinning on forever.
constexpr int kMaxAttempts = 32;

/// Read the remaining bytes from /dev/urandom. Only reached when the kernel
/// interface above is missing or refused, so the extra file descriptor is not
/// on any normal path.
inline bool fill_from_device(char* out, std::size_t count) {
  FILE* source = std::fopen("/dev/urandom", "rb");
  if (source == nullptr) return false;
  std::size_t filled = 0;
  while (filled < count) {
    const std::size_t got = std::fread(out + filled, 1, count - filled, source);
    if (got == 0) break;
    filled += got;
  }
  std::fclose(source);
  return filled == count;
}

}  // namespace secure_random_detail

/// Fill @p out with @p count bytes that an attacker cannot predict.
///
/// Returns false only when the operating system refused every source, which
/// means the process should treat the secret as unavailable rather than reuse
/// predictable bytes. A zero-length fill succeeds and touches nothing; a null
/// buffer with a non-zero count fails.
inline bool fill_secure_random(char* out, std::size_t count) {
  if (count == 0) return true;
  if (out == nullptr) return false;

#if defined(_WIN32)
  std::size_t filled = 0;
  for (int attempt = 0; attempt < secure_random_detail::kMaxAttempts;
       ++attempt) {
    unsigned int value = 0;
    if (rand_s(&value) != 0) return false;
    const std::size_t chunk =
        count - filled < sizeof(value) ? count - filled : sizeof(value);
    std::memcpy(out + filled, &value, chunk);
    filled += chunk;
    if (filled == count) return true;
  }
  return false;
#elif defined(__APPLE__)
  std::size_t filled = 0;
  for (int attempt = 0; attempt < secure_random_detail::kMaxAttempts;
       ++attempt) {
    // getentropy caps a single call at 256 bytes.
    const std::size_t chunk = count - filled < 256 ? count - filled : 256;
    if (getentropy(out + filled, chunk) != 0) break;
    filled += chunk;
    if (filled == count) return true;
  }
  return secure_random_detail::fill_from_device(out + filled, count - filled);
#else
  std::size_t filled = 0;
  for (int attempt = 0; attempt < secure_random_detail::kMaxAttempts;
       ++attempt) {
    const ssize_t got = getrandom(out + filled, count - filled, 0);
    if (got > 0) {
      filled += static_cast<std::size_t>(got);
      if (filled == count) return true;
      continue;
    }
    // EINTR means a signal arrived before any byte was copied; retrying is
    // correct. EAGAIN means the pool is not seeded yet, which also resolves.
    if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    break;
  }
  return secure_random_detail::fill_from_device(out + filled, count - filled);
#endif
}

/// Name of the kernel interface fill_secure_random prefers on this build.
/// Used by tests and by the startup summary, so a log line can say where the
/// 2FA secret's entropy came from instead of leaving it implicit.
inline const char* secure_random_source() {
#if defined(_WIN32)
  return "rand_s";
#elif defined(__APPLE__)
  return "getentropy";
#else
  return "getrandom";
#endif
}

}  // namespace molink::platform
