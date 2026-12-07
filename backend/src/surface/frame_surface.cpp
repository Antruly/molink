#include "surface/frame_surface.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "platform/host.h"
#include "platform/shared_mapping.h"

namespace molink {
namespace {

constexpr uint32_t kMagic = 0x5255534d;  // "MSUR"
constexpr uint32_t kVersion = 1;
constexpr std::size_t kHeaderBytes = 64;

struct surface_header {
  uint32_t magic;
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  uint64_t sequence;
  uint64_t timestamp_us;
  uint32_t slot_bytes;
  uint32_t reserved[5];
};
static_assert(sizeof(surface_header) <= kHeaderBytes,
              "the header must fit its reserved space");

uint8_t* slots(uint8_t* base) { return base + kHeaderBytes; }

}  // namespace

frame_surface& frame_surface::instance() {
  static frame_surface surface;
  return surface;
}

frame_surface::~frame_surface() { unmap(); }

bool frame_surface::active() const { return mapping_.mapped(); }

std::string frame_surface::path() const { return path_; }

uint64_t frame_surface::sequence() const { return sequence_.load(); }

bool frame_surface::map(int max_width, int max_height) {
  if (mapping_.mapped() && max_width <= max_width_ &&
      max_height <= max_height_) {
    return true;
  }
  unmap();
  if (max_width <= 0 || max_height <= 0) return false;
  max_width_ = max_width;
  max_height_ = max_height;
  slot_bytes_ = static_cast<std::size_t>(max_width) * max_height * 4;
  const std::size_t bytes = kHeaderBytes + slot_bytes_ * 2;

  // The leaf name carries the pid, so two cores (or a stale file from an
  // earlier run) can never publish into each other's surface.
  const std::string file_name =
      "molink-surface-" + std::to_string(platform::process_id()) + ".bin";
  std::string error;
  if (!mapping_.create(file_name, bytes, error)) {
    std::fprintf(stderr, "molink: frame surface unavailable: %s\n",
                 error.c_str());
    max_width_ = 0;
    max_height_ = 0;
    slot_bytes_ = 0;
    return false;
  }
  path_ = mapping_.path();

  std::memset(mapping_.data(), 0, bytes);
  auto* header = static_cast<surface_header*>(mapping_.data());
  header->magic = kMagic;
  header->version = kVersion;
  header->slot_bytes = static_cast<uint32_t>(slot_bytes_);
  return true;
}

void frame_surface::unmap() {
  if (!mapping_.mapped()) {
    path_.clear();
    return;
  }
  mapping_.destroy();
  path_.clear();
  slot_bytes_ = 0;
  max_width_ = 0;
  max_height_ = 0;
}

std::string frame_surface::enable(int max_width, int max_height) {
  if (!map(max_width, max_height)) return std::string();
  return path_;
}

void frame_surface::publish(const uint8_t* pixels, int width, int height,
                            int stride, format pixel_format) {
  if (!mapping_.mapped() || pixels == nullptr) return;
  if (width <= 0 || height <= 0 || width > max_width_ || height > max_height_) {
    return;
  }
  if (stride < width * 4) return;
  // Several viewer proxies can publish to the same surface; keep the double
  // buffer consistent between them.
  std::lock_guard<std::mutex> lock(publish_mutex_);
  const uint64_t next = sequence_.load() + 1;
  uint8_t* target = slots(static_cast<uint8_t*>(mapping_.data())) +
                    platform::slot_parity(next) * slot_bytes_;
  const std::size_t row = static_cast<std::size_t>(width) * 4;
  for (int y = 0; y < height; ++y) {
    std::memcpy(target + static_cast<std::size_t>(y) * row,
                pixels + static_cast<std::size_t>(y) * stride, row);
  }
  auto* header = static_cast<surface_header*>(mapping_.data());
  header->width = static_cast<uint32_t>(width);
  header->height = static_cast<uint32_t>(height);
  header->stride = static_cast<uint32_t>(row);
  header->format = static_cast<uint32_t>(pixel_format);
  header->slot_bytes = static_cast<uint32_t>(slot_bytes_);
  // The shell polls this word from another process: it must observe the filled
  // slot before the new sequence, and never a torn sequence.
  platform::store_release_u64(&header->sequence, next);
  sequence_.store(next);
}

bool init_frame_surface_from_env() {
  const char* flag = std::getenv("MOLINK_SURFACE");
  if (flag == nullptr || *flag == '\0' || std::strcmp(flag, "0") == 0) {
    return false;
  }
  // 4K is the ceiling for the two slots; a smaller screen simply uses less.
  const std::string path = frame_surface::instance().enable(3840, 2160);
  if (!path.empty()) {
    std::fprintf(stderr, "molink: native surface at %s\n", path.c_str());
  }
  return !path.empty();
}

}  // namespace molink
