#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "file_transfer.h"
#include "sha256.h"
#include "util.h"

namespace {
int checks = 0;
int failures = 0;
void expect(bool value, const char* message) {
  ++checks;
  if (!value) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

/// The partial file for upload @p id, whatever the per-instance tag is.
std::filesystem::path find_partial(const std::filesystem::path& home,
                                   const std::string& suffix) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(home, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind(".upload-", 0) == 0 && name.size() > suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return entry.path();
    }
  }
  return fs::path();
}

std::size_t count_partials(const std::filesystem::path& home) {
  namespace fs = std::filesystem;
  std::size_t count = 0;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(home, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind(".upload-", 0) == 0) ++count;
  }
  return count;
}

/// The compact JSON dump writes `"name":N` (with one space after the colon),
/// so pull a number without a full parser.
uint64_t json_number(const std::string& message, const std::string& field) {
  std::size_t pos = message.find("\"" + field + "\"");
  if (pos == std::string::npos) return 0;
  pos = message.find(':', pos);
  if (pos == std::string::npos) return 0;
  ++pos;
  while (pos < message.size() &&
         (message[pos] == ' ' || message[pos] == '\t')) {
    ++pos;
  }
  uint64_t value = 0;
  while (pos < message.size() && message[pos] >= '0' && message[pos] <= '9') {
    value = value * 10 + static_cast<uint64_t>(message[pos] - '0');
    ++pos;
  }
  return value;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

void set_home(const std::filesystem::path& home) {
#if defined(_WIN32)
  _putenv_s("USERPROFILE", home.string().c_str());
#else
  setenv("HOME", home.string().c_str(), 1);
#endif
}

void remove_tree(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
}

std::filesystem::path fresh_home(const char* name) {
  namespace fs = std::filesystem;
  const fs::path home = fs::temp_directory_path() / name;
  std::error_code ec;
  fs::remove_all(home, ec);
  fs::create_directories(home, ec);
  set_home(home);
  return home;
}

void test_download_retries_same_offset_after_backpressure() {
  namespace fs = std::filesystem;
  const fs::path home = fs::temp_directory_path() / "molink-file-transfer-test";
  std::error_code ec;
  fs::remove_all(home, ec);
  fs::create_directories(home, ec);
#if defined(_WIN32)
  _putenv_s("USERPROFILE", home.string().c_str());
#else
  setenv("HOME", home.string().c_str(), 1);
#endif
  const fs::path source = home / "payload.bin";
  {
    std::ofstream file(source, std::ios::binary);
    file << std::string(molink::file_transfer::kChunkBytes + 4, 'x');
  }

  bool accept_send = false;
  int attempts = 0;
  std::vector<uint64_t> offsets;
  std::vector<std::string> json;
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [&accept_send, &attempts, &offsets](uint32_t, uint64_t offset,
                                          const uint8_t*, std::size_t) {
        ++attempts;
        offsets.push_back(offset);
        return accept_send;
      });
  transfer.request("payload.bin");
  expect(!json.empty(), "request announces the download");
  const auto start = molink::file_transfer::clock::now();
  transfer.pull(1, start);
  expect(attempts == 1 && transfer.has_pending(), "rejected pull stays pending");
  transfer.pull(1, start);
  expect(attempts == 1, "duplicate pull does not advance a pending request");
  transfer.retry_pending(start + std::chrono::milliseconds(100));
  expect(attempts == 2 && offsets[0] == 0 && offsets[1] == 0,
         "retry tick attempts the same offset");
  accept_send = true;
  transfer.retry_pending(start + std::chrono::milliseconds(200));
  expect(attempts == 3 && offsets.back() == 0 && !transfer.has_pending(),
         "the first block is delivered without another client pull");
  transfer.retry_pending(start + std::chrono::milliseconds(300));
  expect(attempts == 3, "the next block still needs a new pull");
  transfer.pull(1);
  expect(attempts == 4 && offsets.back() == molink::file_transfer::kChunkBytes,
         "next chunk starts only after accepted data");

  accept_send = false;
  transfer.request("payload.bin");
  transfer.pull(2, start);
  transfer.cancel(2);
  transfer.retry_pending(start + std::chrono::milliseconds(100));
  expect(attempts == 5 && !transfer.has_pending(), "cancel clears the retry");

  transfer.request("payload.bin");
  transfer.pull(3, start);
  transfer.retry_pending(start + std::chrono::seconds(19));
  const auto before_timeout = json.size();
  transfer.retry_pending(start + molink::file_transfer::kRetryTimeout);
  expect(attempts == 7 && !transfer.has_pending() &&
             json.size() == before_timeout + 1 &&
             json.back().find("did not become writable") != std::string::npos,
         "retry deadline reports failure without sending another block");

  transfer.request("payload.bin");
  transfer.pull(4, start);
  transfer.close_all();
  transfer.retry_pending(start + std::chrono::milliseconds(100));
  expect(attempts == 8 && !transfer.has_pending(), "close clears the retry");

  transfer.offer("upload.bin", 4, home.string());
  const auto before_complete = json.size();
  transfer.complete(5, start);
  expect(transfer.has_pending() && json.size() == before_complete &&
             !fs::exists(home / "upload.bin"),
         "early complete does not publish an incomplete upload");
  const std::array<uint8_t, 4> content{'t', 'e', 's', 't'};
  transfer.chunk(5, 0, content.data(), content.size());
  std::ifstream uploaded(home / "upload.bin", std::ios::binary);
  std::array<char, 4> received{};
  uploaded.read(received.data(), received.size());
  // A completing chunk now also emits `file-ack` before `done`, so the exact
  // message count is not the contract: the file lands and `done` is last.
  expect(!transfer.has_pending() && json.size() > before_complete &&
             json.back().find("\"done\"") != std::string::npos &&
             std::string(received.data(), received.size()) == "test",
         "an upload with early complete is saved only after all bytes arrive");
  uploaded.close();

  transfer.offer("short.bin", 4, home.string());
  transfer.complete(6, start);
  transfer.retry_pending(start + molink::file_transfer::kRetryTimeout);
  expect(!transfer.has_pending() && !fs::exists(home / "short.bin") &&
             !fs::exists(find_partial(home, "-6.part")) &&
             json.back().find("file ended early") != std::string::npos,
         "incomplete upload times out and its temporary file is removed");
  fs::remove_all(home, ec);
}
void test_download_and_upload_slots_are_reclaimed() {
  namespace fs = std::filesystem;
  const fs::path home =
      fs::temp_directory_path() / "molink-file-transfer-idle-test";
  std::error_code ec;
  fs::remove_all(home, ec);
  fs::create_directories(home, ec);
#if defined(_WIN32)
  _putenv_s("USERPROFILE", home.string().c_str());
#else
  setenv("HOME", home.string().c_str(), 1);
#endif
  const fs::path source = home / "payload.bin";
  {
    std::ofstream file(source, std::ios::binary);
    file << std::string(64, 'x');
  }

  std::vector<std::string> json;
  const auto accept_chunk = [](uint32_t, uint64_t, const uint8_t*,
                               std::size_t) { return true; };
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  const auto start = molink::file_transfer::clock::now();

  // The fixed slot bound: eight open downloads, the ninth is refused.
  for (int index = 0; index < 8; ++index) {
    transfer.request("payload.bin", start);
  }
  expect(json.size() == 8, "eight downloads are accepted");
  transfer.request("payload.bin", start);
  expect(json.size() == 9 &&
             json.back().find("too many active downloads") != std::string::npos,
         "the ninth download is refused while eight are open");
  expect(transfer.has_transfers() && !transfer.has_pending(),
         "an idle download keeps the retry timer alive without a retry deadline");

  // cancel releases the slot immediately.
  transfer.cancel(3);
  transfer.request("payload.bin", start);
  expect(json.size() == 11 &&
             json.back().find("too many active downloads") ==
                 std::string::npos,
         "cancel releases a download slot for the next request");

  // An abandoned download (panel closed without cancel) ages out after the
  // idle timeout. Only the old one is reclaimed: the seconds-older requests
  // keep the queue full, so the slot count is back at eight.
  std::vector<std::string> idle_json;
  molink::file_transfer idle(
      [&idle_json](std::string value) {
        idle_json.push_back(std::move(value));
      },
      accept_chunk);
  const auto idle_start = molink::file_transfer::clock::now();
  idle.request("payload.bin", idle_start);
  const auto later = idle_start + molink::file_transfer::kIdleTimeout / 2;
  for (int index = 0; index < 7; ++index) {
    idle.request("payload.bin", later);
  }
  idle.request("payload.bin", later);
  expect(idle_json.back().find("too many active downloads") !=
             std::string::npos,
         "idle queue is full before the reclaim");
  idle.retry_pending(idle_start + molink::file_transfer::kIdleTimeout +
                     std::chrono::milliseconds(1));
  idle.request("payload.bin",
               idle_start + molink::file_transfer::kIdleTimeout +
                   std::chrono::milliseconds(1));
  expect(idle_json.back().find("too many active downloads") ==
             std::string::npos,
         "one idle download times out and frees its slot");
  idle.request("payload.bin",
               idle_start + molink::file_transfer::kIdleTimeout +
                   std::chrono::milliseconds(1));
  expect(idle_json.back().find("too many active downloads") !=
             std::string::npos,
         "exactly one slot was reclaimed, not the whole queue");

  // Abandoned uploads are reclaimed the same way, and their partial file is
  // removed.
  std::vector<std::string> upload_json;
  molink::file_transfer uploads(
      [&upload_json](std::string value) {
        upload_json.push_back(std::move(value));
      },
      accept_chunk);
  const auto upload_start = molink::file_transfer::clock::now();
  for (int index = 0; index < 8; ++index) {
    uploads.offer("upload.bin", 0, home.string());
  }
  uploads.offer("upload.bin", 0, home.string());
  expect(upload_json.back().find("too many active uploads") !=
             std::string::npos,
         "the ninth upload is refused while eight are open");
  // The partial name carries a per-instance tag so two cores (or two sessions)
  // cannot collide on `.upload-1.part`.
  const fs::path first_partial = find_partial(home, "-1.part");
  expect(!first_partial.empty(), "an open upload owns its partial file");
  uploads.retry_pending(upload_start + molink::file_transfer::kIdleTimeout +
                        std::chrono::milliseconds(1));
  expect(!fs::exists(first_partial),
         "an idle upload's partial file is removed on reclaim");
  uploads.offer("upload.bin", 0, home.string());
  expect(upload_json.back().find("too many active uploads") ==
             std::string::npos,
         "the reclaimed upload slot can be reused");

  fs::remove_all(home, ec);
}

/// The compact JSON dump writes `"id":N`, so pull the number without a parser.
uint32_t id_in(const std::string& message) {
  std::size_t pos = message.find("\"id\"");
  if (pos == std::string::npos) return 0;
  pos = message.find(':', pos);
  if (pos == std::string::npos) return 0;
  ++pos;
  while (pos < message.size() &&
         (message[pos] == ' ' || message[pos] == '\t')) {
    ++pos;
  }
  uint32_t value = 0;
  while (pos < message.size() && message[pos] >= '0' && message[pos] <= '9') {
    value = value * 10 + static_cast<uint32_t>(message[pos] - '0');
    ++pos;
  }
  return value;
}

void test_upload_paths_and_mkdir() {
  namespace fs = std::filesystem;
  const fs::path home =
      fs::temp_directory_path() / "molink-file-transfer-paths-test";
  std::error_code ec;
  fs::remove_all(home, ec);
  fs::create_directories(home, ec);
#if defined(_WIN32)
  _putenv_s("USERPROFILE", home.string().c_str());
#else
  setenv("HOME", home.string().c_str(), 1);
#endif
  std::vector<std::string> json;
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });

  auto accept = [&](const std::string& name, uint64_t size) {
    transfer.offer(name, size, home.string());
    const uint32_t id = id_in(json.back());
    expect(id != 0,
           "a relative upload name is accepted");
    return id;
  };
  auto finish = [&](uint32_t id, const std::string& text) {
    std::vector<uint8_t> bytes(text.begin(), text.end());
    transfer.chunk(id, 0, bytes.data(), bytes.size());
    transfer.complete(id);
  };

  // A client that has no directory support sends only a bare file name; that
  // path must behave exactly as before.
  finish(accept("plain.txt", 5), "hello");
  expect(fs::exists(home / "plain.txt"),
         "a bare file name still lands in the destination");

  // A folder drag sends the relative parents and they are recreated.
  finish(accept("photos/2024/a.jpg", 4), "jpeg");
  expect(fs::exists(home / "photos" / "2024" / "a.jpg"),
         "a relative path creates its folders under the destination");

  finish(accept("照片/旅行/海.jpg", 4), "sea!");
  expect(fs::exists(home / "照片" / "旅行" / "海.jpg"),
         "UTF-8 folder and file names survive");

  // Two files with the same relative name stay distinct.
  finish(accept("dup.txt", 1), "a");
  finish(accept("dup.txt", 1), "b");
  expect(fs::exists(home / "dup.txt") && fs::exists(home / "dup (1).txt"),
         "a duplicate name gets a numbered sibling");

  // Absolute paths, drive letters, traversal and reserved device names are
  // all refused before an upload slot or a temporary file is created.
  const char* bad_names[] = {
      "/etc/passwd", "C:\\Windows\\evil.txt", "\\\\server\\share\\x",
      "..\\escape.txt", "a/../../escape.txt", "CON.txt", "nul", "a//b.txt"};
  for (const char* name : bad_names) {
    const std::size_t count = json.size();
    transfer.offer(name, 1, home.string());
    expect(json.size() == count + 1 &&
               json.back().find("invalid file name") != std::string::npos,
           "an unsafe upload path is rejected");
  }
  expect(!fs::exists(home / "etc" / "passwd") &&
             !fs::exists(home / "escape.txt"),
         "rejected paths create nothing under the destination");

  // Empty folders: a successful mkdir says so, and creates every level.
  transfer.mkdir("a/b", home.string());
  expect(json.back().find("mkdir") != std::string::npos &&
             json.back().find("true") != std::string::npos &&
             fs::is_directory(home / "a" / "b"),
         "mkdir creates the nested folder and reports success");
  transfer.mkdir("照片/空 目录/", home.string());
  expect(fs::is_directory(home / "照片" / "空 目录"),
         "mkdir accepts a trailing slash and preserves UTF-8 with spaces");
  transfer.mkdir("a/b", home.string());
  expect(json.back().find("true") != std::string::npos,
         "mkdir over an existing folder is still a success");

  const char* bad_dirs[] = {"/abs", "../up", "C:\\tmp", "\\\\server\\share",
                            "CON", "a//b"};
  for (const char* path : bad_dirs) {
    const std::size_t count = json.size();
    transfer.mkdir(path, home.string());
    expect(json.size() == count + 1 &&
               json.back().find("invalid folder path") != std::string::npos,
           "mkdir rejects an unsafe folder path");
  }

  fs::remove_all(home, ec);
}

/// A resumable upload: the first session writes a prefix and disappears, the
/// second finds the retained `.part`, continues at the host's real offset, and
/// every byte matches a one-shot transfer.
void test_upload_resume_is_byte_identical() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-upload-resume-test");
  const std::size_t size = molink::file_transfer::kChunkBytes * 2 + 137;
  std::string content(size, '\0');
  for (std::size_t index = 0; index < size; ++index) {
    content[index] = static_cast<char>((index * 37 + 11) & 0xff);
  }
  const std::size_t prefix = molink::file_transfer::kChunkBytes + 19;

  std::vector<std::string> json;
  molink::file_transfer sender(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });
  sender.offer("resume.bin", size, home.string(), -1, 0, std::string(),
               "token-one");
  const uint32_t first_id = id_in(json.back());
  expect(first_id != 0, "the first resume offer is accepted");
  sender.chunk(first_id, 0,
               reinterpret_cast<const uint8_t*>(content.data()), prefix);
  sender.close_all();
  expect(count_partials(home) == 1,
         "the dropped session retains exactly one .part");

  json.clear();
  molink::file_transfer receiver(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });
  receiver.offer("resume.bin", size, home.string(), -1, prefix, std::string(),
                 "token-one");
  expect(json_number(json.back(), "offset") == prefix,
         "accept reports the host's contiguous offset");
  expect(json.back().find("\"resumed\":true") != std::string::npos,
         "accept says the upload resumed");
  const uint32_t second_id = id_in(json.back());
  receiver.chunk(second_id, prefix,
                 reinterpret_cast<const uint8_t*>(content.data()) + prefix,
                 size - prefix);
  receiver.complete(second_id);
  const std::string saved = read_file(home / "resume.bin");
  expect(saved == content, "the resumed upload is byte-identical");
  expect(molink::sha256_hex(saved) ==
             molink::sha256_hex(content.data(), content.size()),
         "the resumed upload matches the one-shot SHA-256");
  expect(count_partials(home) == 0, "a completed upload clears its .part");

  // The host may already hold more than the viewer's last acknowledged
  // offset (an ack was lost). Accept must report the larger durable point.
  json.clear();
  molink::file_transfer ahead(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });
  ahead.offer("ahead.bin", size, home.string(), -1, 0, std::string(),
              "token-ahead");
  const uint32_t ahead_id = id_in(json.back());
  const std::size_t durable = molink::file_transfer::kChunkBytes;
  ahead.chunk(ahead_id, 0, reinterpret_cast<const uint8_t*>(content.data()),
              durable);
  ahead.close_all();

  json.clear();
  molink::file_transfer behind(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });
  behind.offer("ahead.bin", size, home.string(), -1, 100, std::string(),
               "token-ahead");
  expect(json_number(json.back(), "offset") == durable,
         "accept corrects a viewer whose offset is behind the .part");
  const uint32_t behind_id = id_in(json.back());
  behind.chunk(behind_id, durable,
               reinterpret_cast<const uint8_t*>(content.data()) + durable,
               size - durable);
  behind.complete(behind_id);
  expect(read_file(home / "ahead.bin") == content,
         "resuming from the host's offset still produces the exact file");

  // An old client sends no offset: it must always start a fresh `.part`, even
  // when a resumable one is on disk.
  json.clear();
  molink::file_transfer legacy(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });
  legacy.offer("legacy.bin", 4, home.string());
  const uint32_t legacy_id = id_in(json.back());
  expect(json_number(json.back(), "offset") == 0,
         "an old client sees offset 0");
  legacy.chunk(legacy_id, 0, reinterpret_cast<const uint8_t*>("old!"), 4);
  legacy.complete(legacy_id);
  expect(read_file(home / "legacy.bin") == "old!",
         "the old client's fire-and-forget upload is unchanged");

  remove_tree(home);
}

/// The retained prefix is only resumed when the optional digest agrees.
void test_upload_resume_digest() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-upload-digest-test");
  const std::string content(70000, 'd');
  const std::size_t prefix = 40000;
  const std::string good =
      molink::sha256_hex(content.data(), prefix);
  const std::string bad = molink::sha256_hex("not the prefix", 14);

  std::vector<std::string> json;
  const auto accept_chunk = [](uint32_t, uint64_t, const uint8_t*,
                               std::size_t) { return true; };
  molink::file_transfer writer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  writer.offer("digest.bin", content.size(), home.string(), -1, 0,
               std::string(), "digest-token");
  const uint32_t id = id_in(json.back());
  writer.chunk(id, 0, reinterpret_cast<const uint8_t*>(content.data()),
               prefix);
  writer.close_all();

  json.clear();
  molink::file_transfer wrong(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  wrong.offer("digest.bin", content.size(), home.string(), -1, prefix, bad,
              "digest-token");
  expect(json_number(json.back(), "offset") == 0,
         "a mismatched digest refuses to resume");
  wrong.cancel(id_in(json.back()));

  json.clear();
  molink::file_transfer right(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  right.offer("digest.bin", content.size(), home.string(), -1, prefix, good,
              "digest-token");
  expect(json_number(json.back(), "offset") == prefix,
         "a matching digest resumes at the prefix");
  const uint32_t resumed = id_in(json.back());
  right.chunk(resumed, prefix,
              reinterpret_cast<const uint8_t*>(content.data()) + prefix,
              content.size() - prefix);
  right.complete(resumed);
  expect(read_file(home / "digest.bin") == content,
         "the digest-checked resume is exact");

  remove_tree(home);
}

void test_part_retention_grace() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-part-retention-test");
  const auto start = molink::file_transfer::clock::now();
  std::vector<std::string> json;
  const auto accept_chunk = [](uint32_t, uint64_t, const uint8_t*,
                               std::size_t) { return true; };
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);

  transfer.offer("keep.bin", 10, home.string(), -1, 0, std::string(),
                 "keep-token");
  const uint32_t id = id_in(json.back());
  transfer.chunk(id, 0, reinterpret_cast<const uint8_t*>("abcd"), 4);
  transfer.close_all();
  const fs::path part = find_partial(home, "-" + std::to_string(id) + ".part");
  expect(!part.empty() && fs::exists(part),
         "a dropped session retains its .part");
  molink::file_transfer::sweep_orphans(start + std::chrono::seconds(59));
  expect(fs::exists(part), "the .part survives inside the 60 s grace");
  // The grace starts when close_all() runs, a little after `start`, so give
  // it a comfortable margin rather than racing the registration timestamp.
  molink::file_transfer::sweep_orphans(
      start + molink::file_transfer::kResumeGrace + std::chrono::seconds(5));
  expect(!fs::exists(part), "the .part is deleted after the grace elapses");

  // A fully received upload whose `complete` never arrived is also worth
  // keeping: a reconnect can commit it without resending a byte.
  transfer.offer("whole.bin", 4, home.string(), -1, 0, std::string(),
                 "whole-token");
  const uint32_t whole_id = id_in(json.back());
  transfer.chunk(whole_id, 0, reinterpret_cast<const uint8_t*>("full"), 4);
  transfer.close_all();
  const fs::path whole =
      find_partial(home, "-" + std::to_string(whole_id) + ".part");
  expect(!whole.empty() && fs::exists(whole),
         "a fully transferred but uncommitted upload is retained");

  // An explicit cancel still deletes at once.
  transfer.offer("cancel.bin", 8, home.string(), -1, 0, std::string(),
                 "cancel-token");
  const uint32_t cancel_id = id_in(json.back());
  transfer.chunk(cancel_id, 0, reinterpret_cast<const uint8_t*>("xx"), 2);
  transfer.cancel(cancel_id);
  expect(find_partial(home, "-" + std::to_string(cancel_id) + ".part").empty(),
         "cancel removes the .part immediately");

  // Reconnect after a full transfer: accept reports size, and the existing
  // bytes are committed by `complete` with no resend.
  json.clear();
  molink::file_transfer finish(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  finish.offer("whole.bin", 4, home.string(), -1, 4, std::string(),
               "whole-token");
  expect(json_number(json.back(), "offset") == 4,
         "accept reports that every byte is already present");
  finish.complete(id_in(json.back()));
  expect(read_file(home / "whole.bin") == "full",
         "complete commits the retained full upload");

  molink::file_transfer::sweep_orphans(
      molink::file_transfer::clock::now() +
      molink::file_transfer::kResumeGrace * 2);
  remove_tree(home);
}

// The host's storage layout: a viewer that sends no `dest` is answered with
// <root>/<id>/<date>, and a second file of the same name must not overwrite
// the first. A provider is read once per offer, so a later root change only
// affects the next transfer.
void test_default_destination_provider() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-default-destination-test");
  const fs::path target = home / "CBM-RPH-3NZ" / "2026-11-26";

  std::vector<std::string> json;
  const auto accept_chunk = [](uint32_t, uint64_t, const uint8_t*,
                               std::size_t) { return true; };
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  transfer.set_default_destination([&target]() { return target.string(); });

  transfer.offer("report.docx", 4, std::string());
  expect(!json.empty() && json.back().find("\"accept\"") != std::string::npos,
         "an empty dest is accepted through the default provider");
  expect(json.back().find(target.string()) != std::string::npos,
         "the accept reply names the default device/date folder");
  const uint32_t first = id_in(json.back());
  transfer.chunk(first, 0,
                 reinterpret_cast<const uint8_t*>("test"), 4);
  transfer.complete(first);
  expect(fs::exists(target / "report.docx"),
         "the received file lands under <root>/<id>/<date>");

  transfer.offer("report.docx", 4, std::string());
  const uint32_t second = id_in(json.back());
  transfer.chunk(second, 0,
                 reinterpret_cast<const uint8_t*>("next"), 4);
  transfer.complete(second);
  expect(fs::exists(target / "report.docx") &&
             fs::exists(target / "report (1).docx"),
         "a repeated name becomes (1) instead of overwriting");
  expect(read_file(target / "report.docx") == "test",
         "the first file keeps its bytes");

  // Empty return keeps the historical ~/moLink fallback for a caller that has
  // no provider.
  json.clear();
  molink::file_transfer legacy(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  legacy.set_default_destination([]() { return std::string(); });
  legacy.offer("fallback.bin", 2, std::string());
  expect(json.back().find("\"accept\"") != std::string::npos,
         "an empty provider result falls back instead of failing");

  std::error_code ec;
  fs::remove_all(home, ec);
}

void test_write_sandbox() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-write-sandbox-test");
  const fs::path allowed = home / "allowed";
  const fs::path outside = home / "outside";
  std::error_code ec;
  fs::create_directories(allowed, ec);
  fs::create_directories(outside, ec);
  {
    std::ofstream secret(outside / "secret.txt", std::ios::binary);
    secret << "nope";
  }

  std::vector<std::string> json;
  const auto accept_chunk = [](uint32_t, uint64_t, const uint8_t*,
                               std::size_t) { return true; };
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  transfer.set_write_policy([&allowed]() {
    molink::file_transfer::write_policy policy;
    policy.enabled = true;
    policy.roots.push_back(allowed.string());
    return policy;
  });

  transfer.offer("inside.txt", 2, allowed.string());
  expect(json.back().find("\"accept\"") != std::string::npos,
         "an upload inside the sandbox root is accepted");
  const uint32_t inside_id = id_in(json.back());
  transfer.chunk(inside_id, 0, reinterpret_cast<const uint8_t*>("ok"), 2);
  transfer.complete(inside_id);
  expect(fs::exists(allowed / "inside.txt"),
         "the in-root upload lands on disk");

  json.clear();
  transfer.offer("escape.txt", 2, outside.string());
  expect(json.back().find("\"action\":\"forbidden_path\"") !=
             std::string::npos &&
             json.back().find("\"ok\":false") != std::string::npos &&
             json.back().find(allowed.string()) != std::string::npos,
         "an upload outside the root answers forbidden_path with the root");
  expect(!fs::exists(outside / "escape.txt"),
         "a forbidden upload creates nothing");

  json.clear();
  transfer.mkdir("nested", outside.string());
  expect(json.back().find("\"action\":\"forbidden_path\"") !=
             std::string::npos &&
             !fs::exists(outside / "nested"),
         "mkdir outside the root is refused before it creates anything");
  transfer.mkdir("nested", allowed.string());
  expect(json.back().find("\"ok\":true") != std::string::npos &&
             fs::is_directory(allowed / "nested"),
         "mkdir inside the root still works");

  json.clear();
  transfer.request((outside / "secret.txt").string());
  expect(json.back().find("\"action\":\"forbidden_path\"") !=
             std::string::npos,
         "a download source outside the root is refused when sandboxed");

  // Off by default: the same destination is accepted.
  json.clear();
  molink::file_transfer open(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  open.set_write_policy([]() { return molink::file_transfer::write_policy{}; });
  open.offer("free.txt", 2, outside.string());
  expect(json.back().find("\"accept\"") != std::string::npos,
         "the sandbox is off by default");

  // Enabled with no configured root falls back to ~/moLink.
  json.clear();
  molink::file_transfer fallback(
      [&json](std::string value) { json.push_back(std::move(value)); },
      accept_chunk);
  fallback.set_write_policy([]() {
    molink::file_transfer::write_policy policy;
    policy.enabled = true;
    return policy;
  });
  fallback.offer("fallback.txt", 2, outside.string());
  expect(json.back().find("\"action\":\"forbidden_path\"") !=
             std::string::npos,
         "an enabled sandbox without roots defaults to ~/moLink");
  fallback.offer("fallback.txt", 2, std::string());
  expect(json.back().find("\"accept\"") != std::string::npos,
         "the default receive folder is inside the default root");

  fs::remove_all(home, ec);
}

void test_download_pull_offset() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-download-offset-test");
  const std::size_t size = molink::file_transfer::kChunkBytes * 2 + 77;
  std::string content(size, '\0');
  for (std::size_t index = 0; index < size; ++index) {
    content[index] = static_cast<char>((index * 13 + 5) & 0xff);
  }
  {
    std::ofstream out(home / "source.bin", std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  std::vector<std::string> json;
  std::vector<std::pair<uint64_t, std::string>> chunks;
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [&chunks](uint32_t, uint64_t offset, const uint8_t* data,
                std::size_t len) {
        chunks.emplace_back(
            offset, std::string(reinterpret_cast<const char*>(data), len));
        return true;
      });

  transfer.request("source.bin");
  expect(json.back().find("\"action\":\"sending\"") != std::string::npos,
         "request announces the download");
  const uint32_t id = id_in(json.back());
  const uint64_t resume = molink::file_transfer::kChunkBytes + 31;
  transfer.pull(id, resume);
  expect(!chunks.empty() && chunks.back().first == resume,
         "pull with an offset seeks the host file");
  // Keep that first resumed chunk: it is real data after the saved prefix,
  // and dropping it would leave a hole in the reconstruction below.
  while (transfer.has_transfers()) {
    transfer.pull(id);
  }
  std::string received(size, '\0');
  for (const auto& chunk : chunks) {
    if (chunk.first >= size) continue;
    // `size` is 64-bit and `size()` is size_t, which is 32-bit on the Windows
    // 7 x86 build; min() needs both sides to be the same type.
    const std::uint64_t take =
        (std::min)(static_cast<std::uint64_t>(chunk.second.size()),
                   size - chunk.first);
    received.replace(chunk.first, static_cast<std::size_t>(take),
                     chunk.second.data(), static_cast<std::size_t>(take));
  }
  // The prefix was already saved before the reconnect.
  received.replace(0, static_cast<std::size_t>(resume),
                   content.data(), static_cast<std::size_t>(resume));
  expect(received == content,
         "a download resumed at an offset reconstructs the exact file");
  expect(molink::sha256_hex(received) ==
             molink::sha256_hex(content.data(), content.size()),
         "the resumed download matches the source SHA-256");

  // An offset at or past EOF ends the transfer immediately.
  json.clear();
  chunks.clear();
  transfer.request("source.bin");
  const uint32_t eof_id = id_in(json.back());
  transfer.pull(eof_id, size);
  expect(!transfer.has_transfers() &&
             json.back().find("\"action\":\"eof\"") != std::string::npos,
         "pulling at the file size answers eof without reading");

  remove_tree(home);
}

/// Several uploads in a row over one host instance, including a repeated
/// name. Every transfer must be accepted, committed and byte-identical, the
/// repeated name must get its own path, and no upload slot/`.part` may leak.
void test_consecutive_uploads_in_one_session() {
  namespace fs = std::filesystem;
  const fs::path home = fresh_home("molink-consecutive-uploads-test");
  std::vector<std::string> json;
  molink::file_transfer transfer(
      [&json](std::string value) { json.push_back(std::move(value)); },
      [](uint32_t, uint64_t, const uint8_t*, std::size_t) { return true; });

  auto upload = [&](const std::string& name, const std::string& content,
                    const std::string& request, std::string& saved_path) {
    json.clear();
    transfer.offer(name, content.size(), home.string(), -1, 0, std::string(),
                   std::string(), request);
    const std::string accept = json.back();
    if (accept.find("\"action\":\"accept\"") == std::string::npos ||
        accept.find("\"request\":\"" + request + "\"") ==
            std::string::npos) {
      return false;
    }
    const uint32_t id = id_in(accept);
    const std::size_t chunk = molink::file_transfer::kChunkBytes;
    for (std::size_t offset = 0; offset < content.size(); offset += chunk) {
      const std::size_t take =
          (std::min)(chunk, content.size() - offset);
      transfer.chunk(id, offset,
                     reinterpret_cast<const uint8_t*>(content.data() + offset),
                     take);
    }
    transfer.complete(id);
    if (json.back().find("\"action\":\"done\"") == std::string::npos) {
      return false;
    }
    saved_path = static_cast<std::string>(json.back());
    return true;
  };

  const std::string first = "first upload payload\n";
  const std::string second(200000, 'b');
  const std::string repeated = "the same name, a different body\n";

  std::string first_path;
  expect(upload("first.txt", first, "req-1", first_path),
         "the first upload is accepted with its request token echoed");
  expect(transfer.has_transfers() == false,
         "the first upload releases its slot when it completes");

  std::string second_path;
  expect(upload("second.txt", second, "req-2", second_path),
         "a second upload with another name succeeds in the same session");

  std::string repeated_path;
  expect(upload("first.txt", repeated, "req-3", repeated_path),
         "a third upload reusing the first name succeeds in the same session");

  // Same name and exactly the same byte length as the first upload: the
  // resume identity collides, yet the completed first file must not make the
  // host refuse or overwrite the second.
  const std::string same_size("first upload payloaX\n");
  std::string same_size_path;
  expect(same_size.size() == first.size(),
         "the same-size duplicate fixture matches the first payload size");
  expect(upload("first.txt", same_size, "req-4", same_size_path),
         "a same-name same-size upload succeeds in the same session");

  auto path_of = [](const std::string& done) -> std::string {
    const std::string key = "\"path\":";
    const std::size_t at = done.find(key);
    if (at == std::string::npos) return std::string();
    const std::size_t open_quote = done.find('"', at + key.size());
    if (open_quote == std::string::npos) return std::string();
    const std::size_t close_quote = done.find('"', open_quote + 1);
    if (close_quote == std::string::npos) return std::string();
    return done.substr(open_quote + 1, close_quote - open_quote - 1);
  };
  const std::string first_saved = path_of(first_path);
  const std::string second_saved = path_of(second_path);
  const std::string repeated_saved = path_of(repeated_path);
  const std::string same_size_saved = path_of(same_size_path);

  expect(!first_saved.empty() && first_saved != second_saved &&
             first_saved != repeated_saved &&
             second_saved != repeated_saved &&
             first_saved != same_size_saved &&
             second_saved != same_size_saved &&
             repeated_saved != same_size_saved,
         "each consecutive upload gets its own final path");
  const std::string on_disk_first =
      read_file(molink::path_from_utf8(first_saved));
  const std::string on_disk_second =
      read_file(molink::path_from_utf8(second_saved));
  const std::string on_disk_repeated =
      read_file(molink::path_from_utf8(repeated_saved));
  const std::string on_disk_same_size =
      read_file(molink::path_from_utf8(same_size_saved));
  expect(on_disk_first == first &&
             molink::sha256_hex(on_disk_first) == molink::sha256_hex(first),
         "the first stored file matches the source bytes and SHA-256");
  expect(on_disk_second == second &&
             molink::sha256_hex(on_disk_second) == molink::sha256_hex(second),
         "the second stored file matches the source bytes and SHA-256");
  expect(on_disk_repeated == repeated &&
             molink::sha256_hex(on_disk_repeated) ==
                 molink::sha256_hex(repeated),
         "the repeated-name stored file matches its source bytes and SHA-256");
  expect(on_disk_same_size == same_size &&
             molink::sha256_hex(on_disk_same_size) ==
                 molink::sha256_hex(same_size),
         "the same-name same-size stored file matches its source bytes and SHA-256");
  expect(count_partials(home) == 0,
         "consecutive uploads leave no temporary .part behind");

  // A refusal must echo the offer token too, so a late rejection cannot be
  // mistaken for the reply to the next upload on the same channel.
  json.clear();
  transfer.offer("CON.txt", 1, home.string(), -1, 0, std::string(),
                 std::string(), "req-bad");
  expect(!json.empty() &&
             json.back().find("\"action\":\"reject\"") !=
                 std::string::npos &&
             json.back().find("\"request\":\"req-bad\"") !=
                 std::string::npos,
         "a rejected offer echoes its request token");
  json.clear();
  transfer.offer("huge.bin", molink::file_transfer::kMaxFileBytes + 1,
                 home.string(), -1, 0, std::string(), std::string(),
                 "req-huge");
  expect(!json.empty() &&
             json.back().find("\"action\":\"reject\"") !=
                 std::string::npos &&
             json.back().find("\"request\":\"req-huge\"") !=
                 std::string::npos,
         "an oversized offer rejection echoes its request token");

  remove_tree(home);
}

}  // namespace

int main() {
  test_download_retries_same_offset_after_backpressure();
  test_download_and_upload_slots_are_reclaimed();
  test_upload_paths_and_mkdir();
  test_upload_resume_is_byte_identical();
  test_upload_resume_digest();
  test_part_retention_grace();
  test_default_destination_provider();
  test_write_sandbox();
  test_download_pull_offset();
  test_consecutive_uploads_in_one_session();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
