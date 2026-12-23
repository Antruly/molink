#include "clipboard_out.h"

#include <algorithm>
#include <cctype>

namespace molink::clipboard_out {
namespace {

std::string lower_ascii(std::string value) {
  for (char& c : value) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z') c = static_cast<char>(u - 'A' + 'a');
  }
  return value;
}

}  // namespace

outbound_plan plan_outbound(
    bool host_stream,
    const std::vector<molink::clipboard_files::entry>& raw) {
  outbound_plan result;
  if (host_stream) {
    const molink::clipboard_files::plan offer =
        molink::clipboard_files::plan_offer_entries(raw);
    result.mode = offer.files.empty() ? outbound_mode::none
                                      : outbound_mode::stream;
    result.files = offer.files;
    result.omitted = offer.omitted;
    result.bytes = offer.bytes;
    return result;
  }

  // Eager fallback: the whole selection must fit the Web's direct-upload
  // caps; there is no prefix upload because the host's clipboard should get
  // the selection the user copied or nothing at all.
  const molink::clipboard_files::plan plan =
      molink::clipboard_files::plan_entries(
          raw, raw.size(), eager_max_file_bytes, eager_max_total_bytes);
  if (plan.files.empty()) {
    result.mode = outbound_mode::none;
    result.omitted = plan.omitted;
    return result;
  }
  if (plan.files.size() != raw.size()) {
    // Either invalid metadata or a limit cut the selection. Web's eager mode
    // is all-or-nothing: one oversized file leaves the whole copy unsent.
    result.mode = outbound_mode::none;
    result.omitted = raw.size();
    return result;
  }
  result.mode = outbound_mode::eager;
  result.files = plan.files;
  result.omitted = plan.omitted;
  result.bytes = plan.bytes;
  return result;
}

bool poll_gate::due(std::uint64_t now_ms, bool enabled, bool connected,
                    std::uint32_t sequence) {
  if (!enabled || !connected) {
    reset();
    return false;
  }
  if (sequence == 0) return false;
  // A clock that moved backwards waits for time to catch up instead of
  // polling on every tick.
  if (armed_ && now_ms < last_poll_ms_) return false;
  if (armed_ && now_ms - last_poll_ms_ < interval_ms_) return false;
  armed_ = true;
  last_poll_ms_ = now_ms;
  if (sequence == last_sequence_) return false;
  last_sequence_ = sequence;
  return true;
}

void poll_gate::mark_read(std::uint32_t sequence, std::uint64_t now_ms) {
  if (sequence != 0) last_sequence_ = sequence;
  last_poll_ms_ = now_ms;
  armed_ = true;
}

void poll_gate::reset() {
  last_poll_ms_ = 0;
  last_sequence_ = 0;
  armed_ = false;
}

bool offer_card::find(std::uint32_t id, offer_card_file* out) const {
  for (const offer_card_file& file : files) {
    if (file.id != id) continue;
    if (out != nullptr) *out = file;
    return true;
  }
  return false;
}

offer_card build_offer_card(
    const std::vector<molink::clipboard_files::entry>& raw,
    std::size_t omitted, bool nested_rdp) {
  offer_card card;
  card.omitted = omitted;
  card.nested_rdp = nested_rdp;
  for (const molink::clipboard_files::entry& entry : raw) {
    if (entry.id == 0 || entry.name.empty()) {
      ++card.omitted;
      continue;
    }
    offer_card_file file;
    file.id = entry.id;
    file.name = entry.name;
    file.size = entry.size;
    card.files.push_back(std::move(file));
    card.total_bytes += entry.size;
  }
  std::stable_sort(card.files.begin(), card.files.end(),
                   [](const offer_card_file& a, const offer_card_file& b) {
                     const std::string left = lower_ascii(a.name);
                     const std::string right = lower_ascii(b.name);
                     if (left != right) return left < right;
                     return a.id < b.id;
                   });
  return card;
}

}  // namespace molink::clipboard_out
