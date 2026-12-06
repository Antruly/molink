#pragma once

#include <cmath>

#include "protocol/frame_packet.h"

namespace molink::protocol {

/// What a viewer's `hello.protocol` / `hello.protocol_min` / `hello.protocol_max`
/// mean for this host.
///
/// `protocol` is the single major wire version older clients send. A viewer
/// that can speak more than one layout states a window instead: `protocol_min`
/// is the oldest version it can read and `protocol_max` the newest. The host
/// accepts the session when the two windows overlap, so a newer viewer that
/// still reads this host's layout keeps working, and a host that raised its
/// floor still serves a viewer that spans it. All three fields are optional:
/// a client built before they existed sends none, which means version 1 — the
/// only version those clients ever spoke.

/// Oldest wire version this host still serves. There has only ever been one
/// layout, so the window is a single version today; the constant exists so the
/// host can state its window before the viewer sends credentials, and so a
/// later retired layout only has to raise this number.
inline constexpr int kProtocolMin = 1;
/// Newest wire version this host serves. Kept as its own name because the
/// packet header and the hello share the same number but are advertised
/// separately.
inline constexpr int kProtocolMax = kProtocolVersion;

/// True when a viewer announcing @p version can be served by this host.
inline bool protocol_version_served(int version) {
  return version >= kProtocolMin && version <= kProtocolMax;
}

enum class hello_version_verdict : unsigned char {
  /// No version field at all: a client from before the fields existed,
  /// treated as version 1.
  absent,
  /// The windows overlap: the session may proceed.
  compatible,
  /// The viewer only speaks versions newer than this host serves. The host
  /// declines instead of decoding a layout it does not know; the viewer's fix
  /// is to update the host or fall back.
  too_new,
  /// The viewer only speaks versions this host no longer serves. The host
  /// declines before the viewer spends a login attempt.
  too_old,
  /// Present but unusable (zero, negative, fractional, not a number, or a
  /// window whose minimum exceeds its maximum). Unknown or malformed fields
  /// must not fail a hello that would otherwise authenticate, so this is
  /// ignored and the session proceeds as version 1.
  invalid,
};

inline const char* hello_version_verdict_name(hello_version_verdict verdict) {
  switch (verdict) {
    case hello_version_verdict::absent:
      return "absent";
    case hello_version_verdict::compatible:
      return "compatible";
    case hello_version_verdict::too_new:
      return "too_new";
    case hello_version_verdict::too_old:
      return "too_old";
    case hello_version_verdict::invalid:
      return "invalid";
  }
  return "unknown";
}

/// The version fields one hello carried, before any judgement. `has_*` mirror
/// whether the JSON had a numeric field of that name.
struct hello_version_claim {
  bool has_version = false;
  double version = 0.0;
  bool has_min = false;
  double min = 0.0;
  bool has_max = false;
  double max = 0.0;

  bool any() const { return has_version || has_min || has_max; }
  bool window_stated() const { return has_min || has_max; }
};

/// Result of reading one hello.
struct hello_version {
  /// The version the viewer advertised, or 0 when the field was missing or
  /// could not be read. 0 is safe to echo in the welcome and to log.
  int claimed = 0;
  /// The version this host will treat the session as speaking.
  int effective = kProtocolVersion;
  hello_version_verdict verdict = hello_version_verdict::absent;

  /// False only when the host must reject the hello.
  bool compatible() const { return verdict != hello_version_verdict::too_new &&
                                    verdict != hello_version_verdict::too_old; }
};

/// A bound is unusable when it is not a whole positive number. Such a value is
/// ignored rather than trusted: a typo must not lock a working client out.
inline bool hello_version_bound_usable(double value) {
  return std::isfinite(value) && value >= 1.0 && value == std::floor(value);
}

/// Judges a hello's version statement against a host window.
///
/// @p host_min / @p host_max default to this build's window; they are
/// parameters so a test can exercise a host that has retired a layout.
///
/// Only "the windows do not overlap" refuses the hello. Anything unreadable is
/// ignored so that strict version checking cannot lock out a client over a
/// typo. An explicit window wins over the legacy single `protocol` field.
inline hello_version negotiate_hello_claim(
    const hello_version_claim& claim, int host_min = kProtocolMin,
    int host_max = kProtocolMax) {
  hello_version out;
  if (!claim.any()) {
    out.verdict = hello_version_verdict::absent;
    return out;
  }
  double viewer_min = 0.0;
  double viewer_max = 0.0;
  if (claim.window_stated()) {
    if ((claim.has_min && !hello_version_bound_usable(claim.min)) ||
        (claim.has_max && !hello_version_bound_usable(claim.max))) {
      out.verdict = hello_version_verdict::invalid;
      return out;
    }
    viewer_min = claim.has_min ? claim.min : static_cast<double>(host_min);
    viewer_max = claim.has_max ? claim.max : static_cast<double>(host_max);
    // A window that ends before it starts says nothing usable.
    if (viewer_min > viewer_max) {
      out.verdict = hello_version_verdict::invalid;
      return out;
    }
  } else {
    if (!hello_version_bound_usable(claim.version)) {
      out.verdict = hello_version_verdict::invalid;
      return out;
    }
    viewer_min = claim.version;
    viewer_max = claim.version;
  }
  // The refused version is reported for the log; it may be huge, in which case
  // 0 says "unrepresentable" instead of wrapping an int.
  auto reportable = [](double value) {
    return value <= 1000.0 ? static_cast<int>(value) : 0;
  };
  if (viewer_min > static_cast<double>(host_max)) {
    out.verdict = hello_version_verdict::too_new;
    out.claimed = reportable(viewer_max);
    return out;
  }
  if (viewer_max < static_cast<double>(host_min)) {
    out.verdict = hello_version_verdict::too_old;
    out.claimed = reportable(viewer_max);
    return out;
  }
  out.verdict = hello_version_verdict::compatible;
  // The highest overlap: never above what this host serves, never below its
  // floor. This is the version the session is carried at, and the version the
  // welcome echoes back.
  out.effective = static_cast<int>(viewer_max < host_max ? viewer_max : host_max);
  out.claimed = out.effective;
  return out;
}

/// Single-field shorthand for `hello.protocol`, kept for callers and tests
/// that predate the window.
inline hello_version negotiate_hello_version(bool present, double value) {
  hello_version_claim claim;
  claim.has_version = present;
  claim.version = value;
  return negotiate_hello_claim(claim);
}

}  // namespace molink::protocol
