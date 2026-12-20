#include "transport/channel_scheduler.h"

#include <algorithm>

namespace molink {
namespace {

bool is_video(transport_channel channel) {
  return channel == transport_channel::video;
}

}  // namespace

bool video_drop_throttle::due(uint64_t now_ms) {
  if (armed_ && now_ms - last_ms_ < interval_ms) return false;
  armed_ = true;
  last_ms_ = now_ms;
  return true;
}

void video_drop_throttle::reset() {
  last_ms_ = 0;
  armed_ = false;
}

video_send_status handle_video_send_result(
    bool accepted, bool transport_open, uint64_t now_ms,
    video_drop_throttle& throttle,
    const std::function<void()>& request_keyframe,
    const std::function<void()>& notify_gap,
    const std::function<void()>& report_error) {
  if (accepted) return video_send_status::sent;
  if (!transport_open) {
    if (report_error) report_error();
    return video_send_status::failed;
  }
  // The link is alive, so the frame was refused by its local queue. Stay
  // silent towards the peer's error banner; ask for a fresh baseline and tell
  // it why, but only once per interval.
  if (throttle.due(now_ms)) {
    if (request_keyframe) request_keyframe();
    if (notify_gap) notify_gap();
  }
  return video_send_status::dropped;
}

channel_scheduler::channel_scheduler() : channel_scheduler(limits()) {}

channel_scheduler::channel_scheduler(limits configured) {
  control_.limit = configured.control_bytes;
  video_.limit = configured.video_bytes;
  audio_.limit = configured.audio_bytes;
  file_.limit = configured.file_bytes;
}

channel_scheduler::queue& channel_scheduler::queue_for(
    transport_channel channel) {
  switch (channel) {
    case transport_channel::control:
      return control_;
    case transport_channel::video:
      return video_;
    case transport_channel::audio:
      return audio_;
    case transport_channel::file:
      return file_;
  }
  return control_;
}

const channel_scheduler::queue& channel_scheduler::queue_for(
    transport_channel channel) const {
  switch (channel) {
    case transport_channel::control:
      return control_;
    case transport_channel::video:
      return video_;
    case transport_channel::audio:
      return audio_;
    case transport_channel::file:
      return file_;
  }
  return control_;
}

bool channel_scheduler::evict_video_for(std::size_t required,
                                        bool incoming_keyframe) {
  // A newer keyframe is a complete decoder refresh point, so all queued video
  // before it (including older keyframes and dependent deltas) is obsolete.
  if (incoming_keyframe) {
    video_.messages.clear();
    video_.bytes = 0;
  }

  // One frame always has to fit, or a single uncompressed keyframe larger than
  // the whole video budget could never be sent at all. Holding it delays newer
  // deltas, which could not be decoded before it anyway.
  if (video_.messages.empty()) return true;

  // Newest frame first: an old frame still queued is latency the viewer pays
  // on every later picture. Discard the oldest deltas until the incoming frame
  // fits. A keyframe is kept: it is the reference point for every delta behind
  // it, so dropping one would not free the chain, it would only break it. If
  // the queue holds nothing but that keyframe, the new delta is accepted over
  // budget -- refusing it would pin the queue behind a frame the link cannot
  // carry and the delay would never come back down.
  while (video_.bytes + required > video_.limit) {
    const auto oldest_delta = std::find_if(
        video_.messages.begin(), video_.messages.end(),
        [](const message& queued) { return !queued.keyframe; });
    if (oldest_delta == video_.messages.end()) break;
    video_.bytes -= oldest_delta->data.size();
    video_.messages.erase(oldest_delta);
    ++dropped_video_;
  }
  return true;
}

std::size_t channel_scheduler::take_dropped_video_frames() {
  const std::size_t dropped = dropped_video_;
  dropped_video_ = 0;
  return dropped;
}

bool channel_scheduler::enqueue(transport_channel channel, const uint8_t* data,
                                std::size_t len, bool keyframe) {
  if (data == nullptr && len != 0) return false;
  queue& target = queue_for(channel);
  if (!is_video(channel)) {
    if (len > target.limit) return false;
    if (len > target.limit - target.bytes) return false;
  } else if (!evict_video_for(len, keyframe)) {
    return false;
  }

  message item;
  item.channel = channel;
  item.keyframe = keyframe;
  if (len != 0) item.data.assign(data, data + len);
  target.bytes += len;
  target.messages.push_back(std::move(item));
  return true;
}

bool channel_scheduler::enqueue_text(const std::string& text) {
  return enqueue_text(transport_channel::control, text);
}

bool channel_scheduler::enqueue_text(transport_channel channel,
                                     const std::string& text) {
  const auto* data = reinterpret_cast<const uint8_t*>(text.data());
  queue& target = queue_for(channel);
  if (text.size() > target.limit - target.bytes) {
    return false;
  }
  message item;
  item.channel = channel;
  item.text = true;
  item.data.assign(data, data + text.size());
  target.bytes += item.data.size();
  target.messages.push_back(std::move(item));
  return true;
}

std::size_t channel_scheduler::drain(
    const std::function<bool(const message&)>& send, std::size_t max_messages) {
  if (!send || max_messages == 0) return 0;
  std::size_t sent = 0;
  bool blocked[4] = {false, false, false, false};
  // Control and audio are latency-sensitive; file is deliberately last.
  const transport_channel order[] = {transport_channel::control,
                                     transport_channel::audio,
                                     transport_channel::video,
                                     transport_channel::file};
  while (sent < max_messages) {
    bool progressed = false;
    for (std::size_t index = 0; index < 4; ++index) {
      const transport_channel channel = order[index];
      queue& source = queue_for(channel);
      if (blocked[index] || source.messages.empty()) continue;
      if (!send(source.messages.front())) {
        // Backpressure is scoped to this channel. Preserve its head message,
        // but allow independent channels to make progress during this drain.
        blocked[index] = true;
        continue;
      }
      source.bytes -= source.messages.front().data.size();
      source.messages.pop_front();
      ++sent;
      progressed = true;
      if (sent == max_messages) break;
    }
    if (!progressed) break;
  }
  return sent;
}

std::size_t channel_scheduler::queued_bytes(transport_channel channel) const {
  return queue_for(channel).bytes;
}

std::size_t channel_scheduler::queued_messages(transport_channel channel) const {
  return queue_for(channel).messages.size();
}

bool channel_scheduler::empty() const {
  return control_.messages.empty() && video_.messages.empty() &&
         audio_.messages.empty() && file_.messages.empty();
}

}  // namespace molink
