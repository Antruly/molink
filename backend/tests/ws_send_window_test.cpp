// Shared websocket write window: the h1, h2 (RFC 8441) and h3 (RFC 9220)
// writers each hand whole messages to libuvcpp, so one queue carries every
// channel and a slow viewer turns video into latency ahead of control and
// files. These checks pin the channel split (video 256 KiB share, 256 KiB
// file share, 128 KiB control reserve out of a 640 KiB window) and the
// compile-time probe that reads pending_send_bytes() only where libuvcpp
// exposes it.

#include <cstddef>
#include <cstdio>

// The protocol-only build (MOLINK_BUILD_CORE=OFF) has no libuvcpp on the
// include path, and this check is pure header logic; the h2/h3 feature probes
// below only run when the release headers are actually available.
#if defined(__has_include)
#if __has_include(<uvcpp/uvcpp_config.h>)
#include <uvcpp/uvcpp_config.h>
#endif
#endif
#ifndef UVCPP_NGHTTP2_ENABLE
#define UVCPP_NGHTTP2_ENABLE 0
#endif
#ifndef UVCPP_HTTP3_ENABLE
#define UVCPP_HTTP3_ENABLE 0
#endif

#include "transport/ws_send_window.h"

#if defined(MOLINK_HAVE_H2_WS) && MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE
#include <http2/uvcpp_h2_ws_connection.h>
#endif
#if defined(MOLINK_HAVE_H3_WS) && MOLINK_HAVE_H3_WS && UVCPP_HTTP3_ENABLE
#include <http3/uvcpp_h3_ws_connection.h>
#endif

namespace {

int checks = 0;
int failures = 0;

void expect(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

using molink::connection_pending_send_bytes;
using molink::exposes_pending_send_bytes;
using molink::transport_channel;
using molink::ws_write_action;
using molink::ws_write_admit;

struct connection_with_probe {
  std::size_t queued = 0;
  std::size_t pending_send_bytes() const { return queued; }
};

struct connection_without_probe {
  std::size_t queued = 0;
};

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kVideoShare = 256 * kKiB;
constexpr std::size_t kFileShare = 256 * kKiB;
constexpr std::size_t kControlReserve = 128 * kKiB;
constexpr std::size_t kWindow = kVideoShare + kFileShare + kControlReserve;
constexpr std::size_t kFileLimit = kWindow - kControlReserve;
constexpr std::size_t kVideoLimit =
    kWindow - kControlReserve - kFileShare;

void test_pending_probe_is_optional() {
  static_assert(exposes_pending_send_bytes<connection_with_probe>::value,
                "a connection exposing pending_send_bytes() is detected");
  static_assert(!exposes_pending_send_bytes<connection_without_probe>::value,
                "a connection without the accessor is not detected");
  connection_with_probe with;
  with.queued = 1234;
  connection_without_probe without;
  without.queued = 1234;
  expect(connection_pending_send_bytes(with) == 1234,
         "the probe reads pending_send_bytes() when it exists");
  expect(connection_pending_send_bytes(without) == 0,
         "a connection without the probe reports zero");
}

void test_window_constants() {
  expect(kWindow == 640 * kKiB &&
             molink::kRelayWebSocketWindowBytes == kWindow,
         "the websocket window is 640 KiB");
  expect(molink::kRelayWebSocketReserveBytes == kControlReserve,
         "the control reserve is 128 KiB");
  expect(molink::kRelayWebSocketFileShareBytes == kFileShare,
         "the file share is 256 KiB");
}

void test_video_share_and_keyframe_rule() {
  expect(ws_write_admit(transport_channel::video, kVideoShare, 0) ==
             ws_write_action::accept,
         "video fills its 256 KiB share on an empty queue");
  expect(ws_write_admit(transport_channel::video, kVideoShare + 1, 0) ==
             ws_write_action::accept,
         "a single oversized video frame still goes out on an empty queue");
  expect(ws_write_admit(transport_channel::video, 1, kVideoShare) ==
             ws_write_action::drop_video,
         "video past its share is dropped, not a link failure");
  expect(ws_write_admit(transport_channel::video, kVideoShare + 1, 1) ==
             ws_write_action::drop_video,
         "the oversized frame rule does not apply to a non-empty queue");
  expect(ws_write_admit(transport_channel::video, kVideoShare - 1,
                        kVideoShare - 1) == ws_write_action::drop_video,
         "video cannot cross the share");
}

void test_file_share_survives_saturated_video() {
  expect(ws_write_admit(transport_channel::file, kFileShare, kVideoShare) ==
             ws_write_action::accept,
         "a whole 256 KiB file chunk fits while video saturates its share");
  expect(ws_write_admit(transport_channel::file, kFileShare, kFileShare) ==
             ws_write_action::accept,
         "a file chunk fits at the edge of the 512 KiB file limit");
  expect(ws_write_admit(transport_channel::file, 1, kFileLimit) ==
             ws_write_action::refuse_file,
         "a file chunk past the file limit is refused for retry");
  expect(ws_write_admit(transport_channel::file, kFileLimit + 1, 0) ==
             ws_write_action::refuse_file,
         "a file message larger than the file limit has no empty-queue exception");
}

void test_control_and_audio_use_whole_window() {
  expect(ws_write_admit(transport_channel::control, kControlReserve,
                        kWindow - kControlReserve) ==
             ws_write_action::accept,
         "control fits in its reserve with video and file full");
  expect(ws_write_admit(transport_channel::control, kControlReserve + 1,
                        kWindow - kControlReserve) ==
             ws_write_action::close_policy,
         "control past the whole window closes the session");
  expect(ws_write_admit(transport_channel::audio, kWindow / 2, kWindow / 2) ==
             ws_write_action::accept,
         "audio may use the whole window");
  expect(ws_write_admit(transport_channel::audio, 1, kWindow) ==
             ws_write_action::close_policy,
         "audio past the whole window closes the session");
}

void report_real_probes() {
#if defined(MOLINK_HAVE_H2_WS) && MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE
  std::printf("note: h2 ws exposes pending_send_bytes: %s\n",
              exposes_pending_send_bytes<uvcpp::uvcpp_h2_ws_connection>::value
                  ? "yes"
                  : "no");
#endif
#if defined(MOLINK_HAVE_H3_WS) && MOLINK_HAVE_H3_WS && UVCPP_HTTP3_ENABLE
  std::printf("note: h3 ws exposes pending_send_bytes: %s\n",
              exposes_pending_send_bytes<uvcpp::uvcpp_h3_ws_connection>::value
                  ? "yes"
                  : "no");
#endif
}

}  // namespace

int main() {
  test_pending_probe_is_optional();
  test_window_constants();
  test_video_share_and_keyframe_rule();
  test_file_share_survives_saturated_video();
  test_control_and_audio_use_whole_window();
  report_real_probes();
  if (failures != 0) {
    std::fprintf(stderr, "%d of %d check(s) failed\n", failures, checks);
    return 1;
  }
  std::printf("ws send window: %d check(s) passed\n", checks);
  return 0;
}
