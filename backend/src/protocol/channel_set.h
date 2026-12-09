#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace molink::protocol {

/// The logical channels a session can carry over its single connection.
///
/// The wire types already name their payload (`clipboard-sync`, audio frames,
/// file packets), but until now a viewer had no way to say "I do not want this
/// channel at all". It had to advertise decoders and then simply ignore what
/// arrived. This set is the negotiation vocabulary: the viewer lists the
/// channels it wants in `hello`, the host answers with the intersection it
/// will actually carry.
enum class session_channel : uint8_t {
  video = 0,
  audio = 1,
  input = 2,
  clipboard = 3,
  files = 4,
  chat = 5,
  /// Terminal bytes over this same connection; the host drops it from the
  /// intersection when the remote-terminal setting is off.
  terminal = 6,
};

inline constexpr uint32_t channel_count = 7;

constexpr uint32_t channel_bit(session_channel channel) {
  return 1u << static_cast<uint32_t>(channel);
}

/// Channels this host can carry. `terminal` belongs here because the session
/// connection serves it; the hello path clears the bit again when the
/// remote-terminal switch is off, so the welcome never advertises a channel
/// that will be refused.
inline constexpr uint32_t kHostChannels =
    channel_bit(session_channel::video) | channel_bit(session_channel::audio) |
    channel_bit(session_channel::input) |
    channel_bit(session_channel::clipboard) |
    channel_bit(session_channel::files) | channel_bit(session_channel::chat) |
    channel_bit(session_channel::terminal);

/// What a session gets when it never declared a set. Every client built before
/// this field keeps exactly the traffic it had.
inline constexpr uint32_t kChannelsAll = kHostChannels;


/// A viewer that lists its channels but leaves out video asked for a session
/// without a picture: file transfer, chat or terminal only. The host must not
/// send frames to it (and must not count it in "every viewer decodes X").
constexpr bool channels_want_video(uint32_t channels) {
  return (channels & channel_bit(session_channel::video)) != 0;
}

constexpr const char* channel_name(session_channel channel) {
  switch (channel) {
    case session_channel::video:
      return "video";
    case session_channel::audio:
      return "audio";
    case session_channel::input:
      return "input";
    case session_channel::clipboard:
      return "clipboard";
    case session_channel::files:
      return "files";
    case session_channel::chat:
      return "chat";
    case session_channel::terminal:
      return "terminal";
  }
  return "unknown";
}

/// Exact, case-sensitive match: a typo must not silently enable a channel the
/// viewer meant to leave out, and an unknown name is reported, not guessed.
inline bool channel_from_name(std::string_view name, session_channel& out) {
  for (uint32_t index = 0; index < channel_count; ++index) {
    const auto candidate = static_cast<session_channel>(index);
    if (name == channel_name(candidate)) {
      out = candidate;
      return true;
    }
  }
  return false;
}

inline bool channel_enabled(uint32_t mask, session_channel channel) {
  return (mask & channel_bit(channel)) != 0;
}

/// Result of reading the viewer's channel list from `hello`.
struct channel_declaration {
  /// What this session may carry. `kHostChannels` when the viewer did not
  /// declare anything usable.
  uint32_t channels = kHostChannels;
  /// True only when the hello carried a list this host could read. The
  /// welcome echoes the resulting set either way; the flag says whether it
  /// came from the viewer or from the legacy default.
  bool declared = false;
  /// Names the viewer sent that this host does not know (log field).
  unsigned int unknown = 0;
};

/// Read the viewer's channel list: `hello.capabilities.channels`, or the flat
/// `hello.channels` when the nested object has none.
///
/// @p present is false when the hello carried no such key at all (every client
/// built before the field). Rules, chosen so a new field can never break an
/// existing viewer:
///  * no list, or a value that is not an array of strings: treated as absent,
///    the session gets `kHostChannels` exactly as before;
///  * an empty array is an explicit "no channels": a deliberate opt-out;
///  * known names are kept, unknown names are counted and ignored;
///  * a list with no known name at all is also treated as absent, because the
///    likely cause is a typo or a newer vocabulary, and silently disabling
///    every channel over that is worse than keeping the old behaviour.
inline channel_declaration read_channel_names(
    bool present, const std::vector<std::string>& names) {
  channel_declaration out;
  if (!present) return out;
  if (names.empty()) {
    out.declared = true;
    out.channels = 0;
    return out;
  }
  uint32_t mask = 0;
  unsigned int recognized = 0;
  for (const std::string& name : names) {
    session_channel channel;
    if (!channel_from_name(name, channel)) {
      ++out.unknown;
      continue;
    }
    ++recognized;
    mask |= channel_bit(channel);
  }
  if (recognized == 0) return out;  // nothing understood: legacy default
  out.declared = true;
  out.channels = mask & kHostChannels;
  return out;
}

/// Names the viewer asked for that this host did not grant, in the same enum
/// order as channel_list_string. The welcome and `/api/stats` send this next
/// to the granted set: a viewer that declared `terminal` while the host has
/// the feature switched off must be able to tell "I never asked" from "the
/// host refused", which a single intersection cannot express.
inline std::vector<std::string> channel_refused_names(uint32_t requested,
                                                      uint32_t granted) {
  std::vector<std::string> out;
  for (uint32_t index = 0; index < channel_count; ++index) {
    const auto channel = static_cast<session_channel>(index);
    if (!channel_enabled(requested, channel)) continue;
    if (channel_enabled(granted, channel)) continue;
    out.push_back(channel_name(channel));
  }
  return out;
}

/// Comma-separated list for logs and the startup summary; never the content of
/// a channel.
inline std::string channel_list_string(uint32_t mask) {
  std::string out;
  for (uint32_t index = 0; index < channel_count; ++index) {
    const auto channel = static_cast<session_channel>(index);
    if (!channel_enabled(mask, channel)) continue;
    if (!out.empty()) out += ',';
    out += channel_name(channel);
  }
  return out.empty() ? std::string("none") : out;
}

}  // namespace molink::protocol
