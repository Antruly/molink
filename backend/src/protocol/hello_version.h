#pragma once

#include <cmath>

#include "protocol/frame_packet.h"

namespace molink::protocol {

/// What a viewer's `hello.protocol` means for this host.
///
/// The field is the major wire version the viewer speaks (`kProtocolVersion`
/// is the only version whose message layout the host knows). It is optional,
/// so every client built before the field existed keeps working: a missing
/// value means version 1, which is what those clients actually send.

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
  /// No `protocol` key: a client from before the field, treated as version 1.
  absent,
  /// Same major version: the session may proceed.
  compatible,
  /// A newer major version. The host declines instead of decoding a layout it
  /// does not know; the viewer's fix is to update the host or fall back.
  too_new,
  /// Present but unusable (zero, negative, fractional, not a number). Unknown
  /// or malformed fields must not fail a hello that would otherwise
  /// authenticate, so this is ignored and the session proceeds as version 1.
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
    case hello_version_verdict::invalid:
      return "invalid";
  }
  return "unknown";
}

/// Result of reading one hello.
struct hello_version {
  /// The version the viewer advertised, or 0 when the field was missing or
  /// could not be read. 0 is safe to echo in the welcome and to log.
  int claimed = 0;
  /// The version this host will treat the session as speaking.
  int effective = kProtocolVersion;
  hello_version_verdict verdict = hello_version_verdict::absent;

  /// False only when the host must reject the hello.
  bool compatible() const { return verdict != hello_version_verdict::too_new; }
};

/// @p present is false when the hello had no `protocol` key at all; @p value
/// is the numeric value the JSON parser produced.
///
/// Only a larger major version is refused. Anything unreadable is ignored so
/// that strict version checking cannot lock out a client over a typo, and
/// versions below the current one are accepted because there is only one
/// shipping layout.
inline hello_version negotiate_hello_version(bool present, double value) {
  hello_version out;
  if (!present) {
    out.verdict = hello_version_verdict::absent;
    return out;
  }
  if (!std::isfinite(value) || value < 1.0) {
    out.verdict = hello_version_verdict::invalid;
    return out;
  }
  // Well above any version this host will ever know; refuse without casting
  // an out-of-range double to int.
  if (value > 1000.0) {
    out.verdict = hello_version_verdict::too_new;
    return out;
  }
  const int version = static_cast<int>(value);
  if (static_cast<double>(version) != value) {
    out.verdict = hello_version_verdict::invalid;
    return out;
  }
  out.claimed = version;
  if (version > kProtocolVersion) {
    out.verdict = hello_version_verdict::too_new;
    return out;
  }
  out.effective = version;
  out.verdict = version == kProtocolVersion ? hello_version_verdict::compatible
                                            : hello_version_verdict::invalid;
  return out;
}

}  // namespace molink::protocol
