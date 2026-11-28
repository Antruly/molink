#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "compression.h"
#include "protocol/frame_packet.h"

namespace molink {

/// Outcome of the send-thread tile compressor. Both byte counts are FRAME
/// payload sizes (the 16-byte frame header, tile table and tile bytes), so
/// `wire_bytes / raw_bytes` is the on-the-wire saving of this pass.
struct tile_deflate_stats {
  std::size_t raw_bytes = 0;
  std::size_t wire_bytes = 0;
  std::size_t tiles = 0;
  bool compressed = false;
};

/// Compress a FRAME payload's tile bodies on the **send** thread.
///
/// Only the bytes after the frame header and tile table are compressed; the
/// header and table stay plain so a receiver can always parse the frame. Each
/// tile becomes its own zlib stream in the same order, and the frame codec is
/// switched to the matching `deflate_*` value (the existing wire encoding the
/// browser and native clients already decode), plus `kFrameFlagDeflated`.
///
/// Capability negotiation lives here so it can be unit-tested: when
/// @p negotiated or @p enabled is false, or the build has no zlib, this
/// returns false and @p out is untouched — the caller sends the raw frame
/// exactly as an old host would. It also returns false when compression saves
/// less than 10% (the issue's "compressible" rule): spending CPU and adding a
/// per-tile header to an already-random picture is not worth it.
///
/// @param encoder Reused per session; its z_stream is reset, not reallocated.
bool deflate_tile_frame(const std::vector<uint8_t>& payload, bool negotiated,
                        bool enabled, deflate_encoder& encoder,
                        std::vector<uint8_t>& out, tile_deflate_stats& stats,
                        std::string& err);

}  // namespace molink
