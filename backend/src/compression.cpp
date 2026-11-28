#include "compression.h"

#if MOLINK_HAVE_ZLIB
#include <zlib.h>
#endif

namespace molink {
namespace {

#if MOLINK_HAVE_ZLIB
/// zlib can emit a few bytes of framing beyond what a single deflate() call
/// takes when the output buffer is full; keep headroom so deflate finishes in
/// one pass for the tile sizes this project sends.
constexpr std::size_t kDeflateHeadroom = 64;
#endif

}  // namespace

bool compression_available() {
#if MOLINK_HAVE_ZLIB
  return true;
#else
  return false;
#endif
}

bool deflate_buffer(const uint8_t* data, std::size_t len, int level,
                    std::vector<uint8_t>& out, std::string& err) {
#if MOLINK_HAVE_ZLIB
  if (len == 0) {
    out.clear();
    return true;
  }
  if (level < 1) level = 1;
  if (level > 9) level = 9;
  if (len > static_cast<std::size_t>(uLongf(-1))) {
    err = "tile is too large for zlib";
    return false;
  }

  // compressBound is an upper bound for deflate; +64 covers the zlib wrapper
  // on builds where compressBound is conservative.
  uLongf bound = compressBound(static_cast<uLong>(len));
  out.resize(static_cast<std::size_t>(bound) + 64);
  const int rc = compress2(out.data(), &bound, data, static_cast<uLong>(len),
                           level);
  if (rc != Z_OK) {
    err = "zlib compress2 failed with " + std::to_string(rc);
    out.clear();
    return false;
  }
  out.resize(static_cast<std::size_t>(bound));
  return true;
#else
  (void)data;
  (void)len;
  (void)out;
  err = "built without zlib";
  return false;
#endif
}

struct deflate_encoder::impl {
  int level = 1;
#if MOLINK_HAVE_ZLIB
  z_stream stream{};
  bool ready = false;
  /// Reused output scratch. `compress()` still copies the finished stream into
  /// the caller's buffer so the caller can own/move it; the scratch only keeps
  /// the streaming loop from allocating on every call.
  std::vector<uint8_t> scratch;
#endif
};

deflate_encoder::deflate_encoder(int level) : impl_(std::make_unique<impl>()) {
  impl_->level = level < 1 ? 1 : (level > 9 ? 9 : level);
#if MOLINK_HAVE_ZLIB
  impl_->stream.zalloc = Z_NULL;
  impl_->stream.zfree = Z_NULL;
  impl_->stream.opaque = Z_NULL;
  // windowBits 15 = zlib wrapper (RFC 1950), which is what the browser's
  // DecompressionStream("deflate") and the native puff decoder both accept.
  const int rc = deflateInit2(&impl_->stream, impl_->level, Z_DEFLATED, 15,
                              8, Z_DEFAULT_STRATEGY);
  impl_->ready = rc == Z_OK;
#endif
}

deflate_encoder::~deflate_encoder() {
#if MOLINK_HAVE_ZLIB
  if (impl_ && impl_->ready) {
    deflateEnd(&impl_->stream);
    impl_->ready = false;
  }
#endif
}

bool deflate_encoder::compress(const uint8_t* data, std::size_t len,
                               std::vector<uint8_t>& out, std::string& err) {
#if MOLINK_HAVE_ZLIB
  if (len == 0) {
    out.clear();
    return true;
  }
  if (!impl_->ready) {
    err = "zlib deflate stream is not initialised";
    return false;
  }
  if (len > static_cast<std::size_t>(uInt(-1))) {
    err = "tile is too large for one deflate call";
    return false;
  }
  if (deflateReset(&impl_->stream) != Z_OK) {
    err = "zlib deflateReset failed";
    return false;
  }
  impl_->stream.next_in = const_cast<Bytef*>(data);
  impl_->stream.avail_in = static_cast<uInt>(len);

  const std::size_t bound = static_cast<std::size_t>(deflateBound(
                                &impl_->stream, static_cast<uLong>(len))) +
                            kDeflateHeadroom;
  impl_->scratch.resize(bound);
  impl_->stream.next_out = impl_->scratch.data();
  impl_->stream.avail_out = static_cast<uInt>(bound);

  const int rc = deflate(&impl_->stream, Z_FINISH);
  if (rc != Z_STREAM_END) {
    err = "zlib deflate did not finish: " + std::to_string(rc);
    return false;
  }
  const std::size_t produced =
      impl_->stream.total_out;  // reset by deflateReset each call
  out.assign(impl_->scratch.data(), impl_->scratch.data() + produced);
  return true;
#else
  (void)data;
  (void)len;
  (void)out;
  err = "built without zlib";
  return false;
#endif
}

}  // namespace molink
