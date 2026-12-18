// Bounded TCP backlog: video is droppable, reliable channels are not.
#include <cstddef>
#include <cstdio>

#include "transport/tcp_backlog_policy.h"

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

using molink::tcp_backlog_action;
using molink::tcp_backlog_admit;
using molink::transport_channel;

constexpr std::size_t kLimit = 8u * 1024u * 1024u;

void test_room_is_accepted() {
  expect(tcp_backlog_admit(transport_channel::video, 0, 1024, kLimit) ==
             tcp_backlog_action::accept,
         "a video frame with room is queued");
  expect(tcp_backlog_admit(transport_channel::control, kLimit - 10, 10,
                           kLimit) == tcp_backlog_action::accept,
         "a message that exactly fills the queue is accepted");
}

void test_video_is_dropped_not_disconnected() {
  expect(tcp_backlog_admit(transport_channel::video, kLimit - 10, 100,
                           kLimit) == tcp_backlog_action::drop_video,
         "video past the backlog is dropped, not a link failure");
  // Even a video frame bigger than the whole budget is a drop: the session's
  // reliable channels can still make progress.
  expect(tcp_backlog_admit(transport_channel::video, 0, kLimit * 2, kLimit) ==
             tcp_backlog_action::drop_video,
         "an oversized video frame does not fail the link");
}

void test_reliable_channels_still_fail() {
  for (const transport_channel channel :
       {transport_channel::control, transport_channel::audio,
        transport_channel::file}) {
    expect(tcp_backlog_admit(channel, kLimit - 10, 100, kLimit) ==
               tcp_backlog_action::fail_link,
           "a reliable message past the backlog is a genuine failure");
  }
}

void test_video_leaves_a_file_share() {
  // Pin the share values the other bounded writers use (256 KiB each), not
  // just the formula: dropping either reserve must fail this test.
  expect(molink::kTcpControlReserveBytes == 256u * 1024u,
         "the control reserve is 256 KiB");
  expect(molink::kTcpFileShareBytes == 256u * 1024u,
         "the file share is 256 KiB");
  const std::size_t video_limit = kLimit - 256u * 1024u - 256u * 1024u;
  expect(tcp_backlog_admit(transport_channel::video, video_limit - 100, 100,
                           kLimit) == tcp_backlog_action::accept,
         "video fills its slice up to the control reserve and the file share");
  expect(tcp_backlog_admit(transport_channel::video, video_limit, 1,
                           kLimit) == tcp_backlog_action::drop_video,
         "video is dropped once its slice is full, leaving the share free");
  expect(tcp_backlog_admit(transport_channel::file, video_limit,
                           256u * 1024u, kLimit) ==
             tcp_backlog_action::accept,
         "a 256 KiB file chunk still fits after video saturates its slice");
  expect(tcp_backlog_admit(transport_channel::control,
                           video_limit + 256u * 1024u, 256u * 1024u,
                           kLimit) == tcp_backlog_action::accept,
         "control still fits in its reserve with video and file full");
  expect(tcp_backlog_admit(transport_channel::audio, kLimit - 10, 10,
                           kLimit) == tcp_backlog_action::accept,
         "audio may use the whole window");
}

void test_oversized_video_frame_uses_the_empty_queue() {
  const std::size_t video_limit = kLimit - 256u * 1024u - 256u * 1024u;
  expect(tcp_backlog_admit(transport_channel::video, 0, video_limit + 1024,
                           kLimit) == tcp_backlog_action::accept,
         "a single frame larger than its slice goes out on an empty queue");
  expect(tcp_backlog_admit(transport_channel::video, video_limit,
                           video_limit + 1024, kLimit) ==
             tcp_backlog_action::drop_video,
         "the same frame is dropped when video already filled its slice");
}

}  // namespace

int main() {
  test_room_is_accepted();
  test_video_is_dropped_not_disconnected();
  test_reliable_channels_still_fail();
  test_video_leaves_a_file_share();
  test_oversized_video_frame_uses_the_empty_queue();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
