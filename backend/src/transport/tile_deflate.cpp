#include "transport/tile_deflate.h"

#include <utility>
#include <vector>

namespace molink {
namespace {

/// Keep 90% of the raw size as the break-even: below it the frame is worth
/// sending compressed. Matches the issue's "if compressed >= 90% send raw".
constexpr std::size_t kMinSavingPercent = 10;

}  // namespace

bool deflate_tile_frame(const std::vector<uint8_t>& payload, bool negotiated,
                        bool enabled, deflate_encoder& encoder,
                        std::vector<uint8_t>& out, tile_deflate_stats& stats,
                        std::string& err) {
  stats = tile_deflate_stats{};
  stats.raw_bytes = payload.size();
  stats.wire_bytes = payload.size();
  if (!negotiated || !enabled || !compression_available()) {
    // Older viewers must see exactly the bytes an older host produced.
    return false;
  }

  protocol::parsed_frame parsed;
  if (!protocol::parse_frame_payload(payload.data(), payload.size(), parsed,
                                     err)) {
    return false;
  }
  uint8_t deflate_codec = 0;
  if (!protocol::deflate_variant_of(parsed.header.codec, deflate_codec)) {
    // Already deflated (capture-side compression), a codec stream, a JPEG or
    // an empty/control frame: nothing for the send thread to do.
    err.clear();
    return false;
  }
  if (parsed.tiles.empty()) {
    err.clear();
    return false;
  }

  std::size_t raw_total = 0;
  for (const protocol::tile_view& tile : parsed.tiles) {
    raw_total += tile.size;
  }
  if (raw_total == 0) return false;

  std::vector<std::vector<uint8_t>> packed(parsed.tiles.size());
  std::size_t packed_total = 0;
  for (std::size_t i = 0; i < parsed.tiles.size(); ++i) {
    const protocol::tile_view& tile = parsed.tiles[i];
    if (!encoder.compress(tile.data, tile.size, packed[i], err)) {
      // One bad tile means the whole frame stays raw; never send a half
      // compressed frame a viewer cannot decode.
      err.clear();
      return false;
    }
    packed_total += packed[i].size();
  }

  // "Compressed no better than 90% of raw" -> send raw. Comparing totals (not
  // per tile) keeps every tile in one codec, which the protocol requires.
  if (packed_total * 100 >= raw_total * (100 - kMinSavingPercent)) {
    err.clear();
    return false;
  }

  protocol::frame_header header = parsed.header;
  header.codec = deflate_codec;
  header.flags = static_cast<uint8_t>(header.flags |
                                      protocol::kFrameFlagDeflated);
  std::vector<protocol::tile_blob> tiles;
  tiles.reserve(parsed.tiles.size());
  for (std::size_t i = 0; i < parsed.tiles.size(); ++i) {
    protocol::tile_blob blob;
    blob.x = parsed.tiles[i].x;
    blob.y = parsed.tiles[i].y;
    blob.w = parsed.tiles[i].w;
    blob.h = parsed.tiles[i].h;
    blob.flags = parsed.tiles[i].flags;
    blob.data = std::move(packed[i]);
    tiles.push_back(std::move(blob));
  }
  if (!protocol::build_frame_payload(header, tiles, out, err)) {
    out.clear();
    return false;
  }
  stats.tiles = parsed.tiles.size();
  stats.wire_bytes = out.size();
  stats.compressed = true;
  return true;
}

}  // namespace molink
