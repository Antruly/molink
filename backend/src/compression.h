#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace molink {

/// True when the build has zlib and tile compression is possible.
bool compression_available();

/// zlib-wrapped deflate (what `DecompressionStream("deflate")` expects).
/// @p level is 1..9. The capture thread picks a fast level for keyframes and
/// bursts, and a slower one for small delta frames where the CPU is idle.
bool deflate_buffer(const uint8_t* data, std::size_t len, int level,
                    std::vector<uint8_t>& out, std::string& err);

/// One reusable zlib compressor.
///
/// The capture thread already has a capture-side compressor; this one belongs
/// to the **send** thread, where issue #177 wants the per-viewer tile payload
/// compressed. `deflateInit2` allocates several hundred KiB, so a per-frame
/// compressor would churn the allocator at 10 fps. `compress()` resets the
/// same stream instead: one allocation per session, not per frame.
///
/// Not thread-safe (one instance belongs to one session's send path).
class deflate_encoder {
 public:
  /// @p level is a zlib level; the send path uses Z_BEST_SPEED (1).
  explicit deflate_encoder(int level = 1);
  ~deflate_encoder();
  deflate_encoder(const deflate_encoder&) = delete;
  deflate_encoder& operator=(const deflate_encoder&) = delete;

  /// Compress [data, data + len) into @p out as a zlib-wrapped stream. The
  /// internal stream is reset, not reallocated. Returns false when this build
  /// has no zlib or zlib rejects the buffer.
  bool compress(const uint8_t* data, std::size_t len, std::vector<uint8_t>& out,
                std::string& err);

 private:
  struct impl;
  std::unique_ptr<impl> impl_;
};

}  // namespace molink
