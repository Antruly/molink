// Private file writes, driven on the host filesystem: exact bytes, a full
// replace of an existing file, no temporary left behind, and owner-only
// permissions on POSIX.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/private_file.h"

namespace {

namespace fs = std::filesystem;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

std::string read_text(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return std::string();
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

fs::path fresh_directory(const char* name) {
  const fs::path dir = fs::temp_directory_path() / name;
  std::error_code ec;
  fs::remove_all(dir, ec);
  return dir;
}

void test_writes_exact_bytes() {
  const fs::path dir = fresh_directory("molink-private-file-write");
  const fs::path target = dir / "nested" / "settings";
  std::string err;
  expect(molink::platform::write_private_file(
             target.string(), "allow_remote_access=1\ncode=abc\n", err),
         "a write into a missing directory succeeds");
  expect(err.empty(), "a successful write reports no error");
  expect(read_text(target) == "allow_remote_access=1\ncode=abc\n",
         "the file holds exactly the bytes that were written");
  expect(!fs::exists(target.string() + ".tmp"),
         "no temporary is left next to the file");
#if !defined(_WIN32)
  const fs::perms mode = fs::status(target).permissions();
  expect(mode == (fs::perms::owner_read | fs::perms::owner_write),
         "the file is owner read/write only");
#endif
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_replaces_existing_file() {
  const fs::path dir = fresh_directory("molink-private-file-replace");
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path target = dir / "sessions";
  std::string err;
  expect(molink::platform::write_private_file(target.string(),
                                              "first-token second-token\n",
                                              err),
         "the first write succeeds");
  expect(molink::platform::write_private_file(target.string(), "token\n", err),
         "a second write replaces the file");
  expect(read_text(target) == "token\n", "the second write wins");
  expect(err.empty(), "the replace reports no error");
  expect(!fs::exists(target.string() + ".tmp"),
         "the replace leaves no temporary behind");
#if !defined(_WIN32)
  const fs::perms mode = fs::status(target).permissions();
  expect(mode == (fs::perms::owner_read | fs::perms::owner_write),
         "the replaced file is still owner read/write only");
#endif
  fs::remove_all(dir, ec);
}

void test_reports_failure() {
  const fs::path dir = fresh_directory("molink-private-file-failure");
  std::error_code ec;
  fs::create_directories(dir, ec);
  // A regular file where the parent directory should be: the write cannot
  // land, and the caller must get a reason instead of a silent success.
  const fs::path blocker = dir / "blocker";
  {
    std::ofstream out(blocker);
    out << "x";
  }
  std::string err;
  expect(!molink::platform::write_private_file((blocker / "settings").string(),
                                               "x", err),
         "a write under a regular file fails");
  expect(!err.empty(), "the failure carries a reason");
  fs::remove_all(dir, ec);
}

void test_restrict_to_owner() {
#if !defined(_WIN32)
  const fs::path dir = fresh_directory("molink-private-file-mode");
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path target = dir / "token";
  {
    std::ofstream out(target);
    out << "secret";
  }
  ::chmod(target.c_str(), 0644);
  expect(fs::status(target).permissions() !=
             (fs::perms::owner_read | fs::perms::owner_write),
         "the fixture starts with permissions for other users");
  molink::platform::restrict_to_owner(target.string());
  expect(fs::status(target).permissions() ==
             (fs::perms::owner_read | fs::perms::owner_write),
         "restrict_to_owner removes the group and other bits");
  fs::remove_all(dir, ec);
#endif
}

void test_replace_private_file() {
  const fs::path dir = fresh_directory("molink-private-file-swap");
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path target = dir / "settings";
  const fs::path temporary = dir / "settings.tmp";
  {
    std::ofstream out(target);
    out << "old\n";
  }
  {
    std::ofstream out(temporary);
    out << "port_mapping=8080:80\n";
  }
  std::string err;
  expect(molink::platform::replace_private_file(temporary.string(),
                                                target.string(), err),
         "a staged file replaces the target");
  expect(err.empty(), "a successful replace reports no error");
  expect(read_text(target) == "port_mapping=8080:80\n",
         "the target holds the staged bytes");
  expect(!fs::exists(temporary), "the staged file is gone after the replace");

  // A replace that cannot happen must say so and leave the target readable:
  // the settings the host depends on are still there for the next start.
  const fs::path missing = dir / "never-written.tmp";
  expect(!molink::platform::replace_private_file(missing.string(),
                                                 target.string(), err),
         "a missing staged file fails the replace");
  expect(!err.empty(), "the failed replace carries a reason");
  expect(read_text(target) == "port_mapping=8080:80\n",
         "the target survives a failed replace");
  fs::remove_all(dir, ec);
}

}  // namespace

int main() {
  test_writes_exact_bytes();
  test_replaces_existing_file();
  test_reports_failure();
  test_restrict_to_owner();
  test_replace_private_file();
  if (failures == 0) {
    std::printf("private_file: %d checks, 0 failures\n", checks);
    return 0;
  }
  std::printf("private_file: %d checks, %d failures\n", checks, failures);
  return 1;
}
