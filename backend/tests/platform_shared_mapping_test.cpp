// The host/shell picture surface: the platform layer owns where the backing
// file lives and how the sequence word crosses a process boundary. Here the
// rules frame_surface relies on are asserted on the real OS primitives, not on
// a compile-time table: the file is created owner-only, it is exactly the size
// asked for, a second process really sees the published bytes, and the release
// store never exposes a half-written frame as current.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "platform/shared_mapping.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using molink::platform::load_acquire_u64;
using molink::platform::shared_mapping;
using molink::platform::slot_parity;
using molink::platform::store_release_u64;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

constexpr std::size_t kHeaderBytes = 64;
constexpr std::size_t kSlotBytes = 4096;  // 32x32 BGRA: two tiny slots
constexpr std::size_t kTotalBytes = kHeaderBytes + kSlotBytes * 2;
constexpr std::uint32_t kMagic = 0x5255534d;  // "MSUR"

struct surface_header {
  std::uint32_t magic;
  std::uint32_t version;
  std::uint32_t width;
  std::uint32_t height;
  std::uint32_t stride;
  std::uint32_t format;
  std::uint64_t sequence;
  std::uint64_t timestamp_us;
  std::uint32_t slot_bytes;
  std::uint32_t reserved[5];
};

/// A reader half, opened by path the way the shell opens it: a plain view of
/// the file somebody else created.
class reader_view {
 public:
  explicit reader_view(const std::string& path) {
#if defined(_WIN32)
    std::wstring wide(path.begin(), path.end());
    handle_ = ::CreateFileW(wide.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      handle_ = nullptr;
      return;
    }
    HANDLE mapping =
        ::CreateFileMappingW(handle_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr) return;
    data_ = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    ::CloseHandle(mapping);
#else
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return;
    data_ = ::mmap(nullptr, kTotalBytes, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (data_ == MAP_FAILED) data_ = nullptr;
#endif
  }

  ~reader_view() {
#if defined(_WIN32)
    if (data_ != nullptr) ::UnmapViewOfFile(data_);
    if (handle_ != nullptr) ::CloseHandle(handle_);
#else
    if (data_ != nullptr) ::munmap(data_, kTotalBytes);
#endif
  }

  bool open() const { return data_ != nullptr; }
  const surface_header* header() const {
    return static_cast<const surface_header*>(data_);
  }
  const std::uint8_t* slot(std::uint64_t sequence) const {
    const std::uint8_t* base = static_cast<const std::uint8_t*>(data_);
    return base + kHeaderBytes + slot_parity(sequence) * kSlotBytes;
  }

 private:
#if defined(_WIN32)
  void* handle_ = nullptr;
#endif
  void* data_ = nullptr;
};

void test_rejects_empty_input() {
  shared_mapping mapping;
  std::string error;
  expect(!mapping.create("", 64, error), "an empty name is refused");
  expect(!error.empty(), "refusing an empty name explains why");
  expect(!mapping.mapped(), "a refused create leaves nothing mapped");

  error.clear();
  expect(!mapping.create("molink-shared-empty.bin", 0, error),
         "a zero-byte mapping is refused");
  expect(!error.empty(), "refusing a zero size explains why");
}

void test_create_and_destroy() {
  shared_mapping mapping;
  std::string error;
  const std::string name = "molink-shared-create.bin";
  expect(mapping.create(name, kTotalBytes, error),
         "create maps a fresh file");
  expect(mapping.mapped(), "create leaves the object mapped");
  expect(mapping.size() == kTotalBytes, "create honours the requested size");
  expect(!mapping.path().empty(), "create reports the backing path");
  expect(std::filesystem::exists(mapping.path()),
         "the backing file exists after create");
  expect(static_cast<std::size_t>(std::filesystem::file_size(mapping.path())) ==
             kTotalBytes,
         "the backing file has exactly the requested length");

#if !defined(_WIN32)
  struct stat info {};
  expect(::stat(mapping.path().c_str(), &info) == 0,
         "the backing file can be stat'ed");
  expect((info.st_mode & 0777) == 0600,
         "the backing file is owner-only (0600)");
#endif

  // A header written through the view survives a re-read of the same view.
  auto* header = static_cast<surface_header*>(mapping.data());
  header->magic = kMagic;
  header->slot_bytes = static_cast<std::uint32_t>(kSlotBytes);
  store_release_u64(&header->sequence, 1);
  expect(header->magic == kMagic, "the mapped header keeps its magic");
  expect(load_acquire_u64(&header->sequence) == 1,
         "the published sequence reads back");

  const std::string path = mapping.path();
  mapping.destroy();
  expect(!mapping.mapped(), "destroy unmaps the view");
  expect(mapping.path().empty(), "destroy forgets the path");
  expect(!std::filesystem::exists(path),
         "destroy deletes the backing file");

  // A stale file from a previous run must not block the next create, and must
  // not keep its old (possibly wider) permissions.
  {
    const std::filesystem::path stale =
        std::filesystem::path(path).parent_path() / name;
    std::FILE* file = std::fopen(stale.string().c_str(), "wb");
    expect(file != nullptr, "a stale file can be planted for the next create");
    if (file != nullptr) {
      std::fputc('\0', file);
      std::fclose(file);
    }
    expect(mapping.create(name, 128, error),
           "create replaces a stale file of the same name");
    expect(mapping.size() == 128, "the replacement uses the new size");
    expect(static_cast<std::size_t>(
               std::filesystem::file_size(mapping.path())) == 128,
           "the replaced file is truncated to the new size");
    mapping.destroy();
  }
}

void test_sequence_word() {
  std::uint64_t slot = 0;
  store_release_u64(&slot, 42);
  expect(load_acquire_u64(&slot) == 42, "release store and acquire load agree");
  store_release_u64(&slot, 0xffffffffull + 2);
  expect(load_acquire_u64(&slot) == 0xffffffffull + 2,
         "a value above 32 bits survives the store");

  expect(slot_parity(0) == 0 && slot_parity(1) == 1 && slot_parity(2) == 0,
         "the double buffer alternates on the low bit");
  expect(slot_parity(0xffffffffull) == 1,
         "parity stays correct past 32 bits");

  // Null slots are a programming error, not a crash.
  store_release_u64(nullptr, 7);
  expect(load_acquire_u64(nullptr) == 0, "a null slot reads as zero");
}

void publish_frame(shared_mapping& mapping, std::uint64_t sequence) {
  auto* header = static_cast<surface_header*>(mapping.data());
  std::uint8_t* base = static_cast<std::uint8_t*>(mapping.data());
  std::uint8_t* slot = base + kHeaderBytes + slot_parity(sequence) * kSlotBytes;
  std::memset(slot, static_cast<int>(sequence & 0xff), kSlotBytes);
  // The whole slot starts with the sequence, so a reader can tell which frame
  // it is looking at without trusting the header.
  std::memcpy(slot, &sequence, sizeof(sequence));
  header->magic = kMagic;
  header->width = 32;
  header->height = 32;
  header->stride = 128;
  header->slot_bytes = static_cast<std::uint32_t>(kSlotBytes);
  store_release_u64(&header->sequence, sequence);
}

#if !defined(_WIN32)
/// The shell half in a separate process: map the file by path, then follow the
/// sequence word and verify each frame it adopts. It briefly waits between
/// frames so the parent can actually interleave stores and it can run into a
/// torn read if the publication rule ever regresses.
void run_reader(const std::string& path, int report_fd) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    std::uint32_t result[2] = {0, 1};
    (void)!::write(report_fd, result, sizeof(result));
    ::_exit(1);
  }
  void* view = ::mmap(nullptr, kTotalBytes, PROT_READ, MAP_SHARED, fd, 0);
  ::close(fd);
  if (view == MAP_FAILED) {
    std::uint32_t result[2] = {0, 1};
    (void)!::write(report_fd, result, sizeof(result));
    ::_exit(1);
  }
  const auto* header = static_cast<const surface_header*>(view);
  const auto* base = static_cast<const std::uint8_t*>(view);

  std::uint64_t last = 0;
  std::uint32_t adopted = 0;
  std::uint32_t mismatches = 0;
  while (last < 400) {
    const std::uint64_t sequence = load_acquire_u64(&header->sequence);
    if (sequence == 0 || sequence == last) {
      ::sched_yield();
      continue;
    }
    const auto* slot =
        base + kHeaderBytes + slot_parity(sequence) * kSlotBytes;
    std::uint64_t payload = 0;
    std::memcpy(&payload, slot, sizeof(payload));
    // The writer may have moved on while this slot was being read; the frame
    // is only adopted when the header still names it, exactly like the shell.
    if (load_acquire_u64(&header->sequence) != sequence) continue;
    if (header->magic != kMagic || payload != sequence) ++mismatches;
    last = sequence;
    ++adopted;
  }
  const std::uint32_t result[2] = {adopted, mismatches};
  (void)!::write(report_fd, result, sizeof(result));
  ::munmap(view, kTotalBytes);
  ::_exit(0);
}
#endif

void test_second_process_sees_the_frames() {
  shared_mapping mapping;
  std::string error;
  const std::string name = "molink-shared-cross.bin";
  expect(mapping.create(name, kTotalBytes, error),
         "the writer creates the surface");
  if (!mapping.mapped()) return;
  const std::string path = mapping.path();
  publish_frame(mapping, 1);

#if !defined(_WIN32)
  int report[2] = {-1, -1};
  expect(::pipe(report) == 0, "a report pipe can be created");
  const pid_t pid = ::fork();
  expect(pid >= 0, "a reader process can be forked");
  if (pid == 0) {
    ::close(report[0]);
    run_reader(path, report[1]);
    ::_exit(1);  // run_reader never returns
  }
  ::close(report[1]);
  for (std::uint64_t sequence = 2; sequence <= 400; ++sequence) {
    publish_frame(mapping, sequence);
    if (sequence % 20 == 0) ::usleep(200);
  }
  std::uint32_t result[2] = {0, 0};
  const ssize_t got = ::read(report[0], result, sizeof(result));
  ::close(report[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  // A reader that never mapped the file reports back with a mismatch.
  expect(got == static_cast<ssize_t>(sizeof(result)),
         "the reader process reports its result");
  expect(WIFEXITED(status) && WEXITSTATUS(status) == 0,
         "the reader process exits cleanly");
  expect(result[1] == 0,
         "no adopted frame disagrees with its sequence number");
  expect(result[0] >= 2,
         "the reader adopted more than one frame while the writer ran");
  std::fprintf(stderr, "cross-process reader: %u frames adopted, %u wrong\n",
               result[0], result[1]);
#else
  reader_view reader(path);
  expect(reader.open(), "a second handle can open the published surface");
  if (reader.open()) {
    expect(reader.header()->magic == kMagic,
           "the reader sees the header the writer published");
    expect(load_acquire_u64(&reader.header()->sequence) == 1,
           "the reader sees the published sequence");
    std::uint64_t payload = 0;
    std::memcpy(&payload, reader.slot(1), sizeof(payload));
    expect(payload == 1, "the reader sees the frame payload");
  }
  publish_frame(mapping, 2);
  reader_view again(path);
  expect(again.open(), "the surface can be re-opened after a second publish");
  if (again.open()) {
    std::uint64_t payload = 0;
    std::memcpy(&payload, again.slot(2), sizeof(payload));
    expect(load_acquire_u64(&again.header()->sequence) == 2,
           "the re-opened reader sees the newest sequence");
    expect(payload == 2, "the re-opened reader sees the newest payload");
    expect(slot_parity(1) == 1 && slot_parity(2) == 0,
           "consecutive frames land in opposite slots");
  }
#endif
  mapping.destroy();
}

}  // namespace

int main() {
  test_rejects_empty_input();
  test_create_and_destroy();
  test_sequence_word();
  test_second_process_sees_the_frames();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
