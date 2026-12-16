#pragma once

// Runtime address-family policy for the directory dial and for ICE candidate
// gathering. Kept in its own header (no libuv, no settings dependency) so the
// settings round-trip test and the transport's stage test can both include it.
//
// The persisted values live in `app_settings`; `auth_state` applies them here
// so a change takes effect on the next dial without a core restart. The
// environment can still pin the policy (MOLINK_NET_IPV6=0,
// MOLINK_NET_FAMILY_PREFERENCE=ipv4), which is what the tests use.

#include <atomic>
#include <cstdlib>
#include <string>

namespace molink::net {

enum class dial_family_preference {
  /// IPv6 gets a short head start, then IPv4 takes over; a working IPv4 keeps
  /// re-probing IPv6 every `MOLINK_DIAL_IPV6_PROBE_EVERY` dials.
  automatic,
  /// Always try IPv6 first with the dial's full timeout, then fall back to
  /// IPv4. No short head start.
  ipv6,
  /// Always try IPv4 first and never re-probe IPv6.
  ipv4,
};

/// The spelling used by the settings file and the HTTP API.
inline const char* dial_family_preference_name(dial_family_preference value) {
  switch (value) {
    case dial_family_preference::ipv6: return "ipv6";
    case dial_family_preference::ipv4: return "ipv4";
    case dial_family_preference::automatic: break;
  }
  return "auto";
}

/// Strict parse: only the three documented spellings are accepted, so an
/// invalid value from the settings file or the API can be rejected rather than
/// silently turned into `auto` at the point of validation.
inline bool parse_dial_family_preference(const std::string& text,
                                         dial_family_preference& out) {
  if (text == "auto") {
    out = dial_family_preference::automatic;
    return true;
  }
  if (text == "ipv6") {
    out = dial_family_preference::ipv6;
    return true;
  }
  if (text == "ipv4") {
    out = dial_family_preference::ipv4;
    return true;
  }
  return false;
}

inline std::atomic<bool>& dial_ipv6_enabled_runtime() {
  static std::atomic<bool> enabled{true};
  return enabled;
}

inline std::atomic<int>& dial_family_preference_runtime() {
  static std::atomic<int> preference{
      static_cast<int>(dial_family_preference::automatic)};
  return preference;
}

inline void set_dial_ipv6_enabled(bool enabled) {
  dial_ipv6_enabled_runtime().store(enabled);
}

inline void set_dial_family_preference(dial_family_preference preference) {
  dial_family_preference_runtime().store(static_cast<int>(preference));
}

/// The environment pin for the IPv6 switch: -1 unset/unrecognised, 0 off,
/// 1 on. Both directions override the runtime setting so a test can force
/// either state without touching the settings file.
inline int env_flag_state(const char* name) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') return -1;
  std::string text(raw);
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (text == "1" || text == "on" || text == "yes" || text == "true") {
    return 1;
  }
  if (text == "0" || text == "off" || text == "no" || text == "false") {
    return 0;
  }
  return -1;
}

inline bool env_flag_off(const char* name) {
  return env_flag_state(name) == 0;
}

/// Whether any IPv6 address may be used at all. The environment pin wins so a
/// test can force the on/off state without touching the settings file.
inline bool dial_ipv6_allowed() {
  const int pinned = env_flag_state("MOLINK_NET_IPV6");
  if (pinned >= 0) return pinned == 1;
  return dial_ipv6_enabled_runtime().load();
}

/// The family policy in effect. `MOLINK_NET_FAMILY_PREFERENCE` overrides the
/// persisted setting when it names one of the three documented values.
inline dial_family_preference dial_preference() {
  const char* raw = std::getenv("MOLINK_NET_FAMILY_PREFERENCE");
  dial_family_preference parsed = dial_family_preference::automatic;
  if (raw != nullptr && parse_dial_family_preference(raw, parsed)) {
    return parsed;
  }
  return static_cast<dial_family_preference>(
      dial_family_preference_runtime().load());
}

/// Apply the persisted values. An unknown preference string means `auto`,
/// matching how the settings loader treats an invalid value in the file.
inline void apply_dial_settings(bool ipv6_enabled,
                                const std::string& preference) {
  set_dial_ipv6_enabled(ipv6_enabled);
  dial_family_preference parsed = dial_family_preference::automatic;
  if (!parse_dial_family_preference(preference, parsed)) {
    parsed = dial_family_preference::automatic;
  }
  set_dial_family_preference(parsed);
}

}  // namespace molink::net
