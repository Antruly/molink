#include "transport/video_send.h"

#include <chrono>
#include <utility>

#include "protocol/frame_packet.h"

namespace molink {

frame_send_plan plan_frame_send(bool session_has_image,
                                const std::vector<uint8_t>& payload,
                                uint16_t extra_flags) {
  frame_send_plan plan;
  plan.packet_flags = extra_flags;
  // An empty payload answers a pull and says "nothing changed"; it carries no
  // picture and is always safe. The same holds for a tile frame with no tiles
  // (an encoder that still holds the picture): its codec byte is a tile codec,
  // so the stream rule below leaves it alone.
  if (payload.empty()) return plan;
  const uint8_t codec = payload.size() > 6 ? payload[6] : 0;
  if (protocol::frame_payload_is_keyframe(payload.data(), payload.size())) {
    plan.packet_flags |= protocol::kPacketFlagKeyframe;
    return plan;
  }
  if (!session_has_image && protocol::codec_is_stream(codec)) {
    // A stateful-stream delta with no reference: the viewer drops it and asks
    // for a keyframe. Ask from this side and wait instead of spending the link
    // on a frame the receiver cannot use.
    plan.send = false;
    plan.request_keyframe = true;
  }
  return plan;
}

video_packet_result send_frame_packet(
    const std::shared_ptr<session_info>& session, uint16_t flags,
    uint64_t ts_us, const std::vector<uint8_t>& payload) {
  video_packet_result result;
  if (!session) return result;

  // Lock first. This is the only reference the send path is allowed to use;
  // no raw transport pointer survives a teardown.
  std::shared_ptr<session_transport> transport = session->transport.lock();
  if (!transport) {
    result.status = video_packet_status::no_transport;
    return result;
  }

  std::vector<uint8_t> bytes;
  const uint32_t seq = session->out_seq++;
  if (!protocol::encode_packet_into(
          bytes, static_cast<uint8_t>(protocol::packet_type::frame), flags,
          session->id, seq, ts_us, payload.data(), payload.size(),
          result.error)) {
    result.status = video_packet_status::encode_failed;
    return result;
  }

  if (transport->send_binary(transport_channel::video, bytes.data(),
                             bytes.size())) {
    result.status = video_packet_status::sent;
    ++session->frames_sent;
    if (session->frames_sent == 1 && session->connected_ms != 0) {
      // The quality target is connect-to-first-picture; record it on the frame
      // that actually reached the wire, and only once. Same monotonic clock as
      // session_registry's connected_ms (steady_clock milliseconds).
      const uint64_t now = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
      if (now >= session->connected_ms) {
        session->first_frame_latency_ms = now - session->connected_ms;
      }
    }
    return result;
  }

  result.status = transport->is_open() ? video_packet_status::refused_open
                                       : video_packet_status::refused_closed;
  return result;
}

}  // namespace molink
