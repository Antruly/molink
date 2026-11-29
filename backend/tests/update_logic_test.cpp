// Self-update rules. Nothing here touches the network, a release server or an
// installer: these are the decisions the updater makes before it is allowed to
// download anything, plus the command lines it builds.
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "sha256.h"
#include "update_logic.h"
#include "update_service.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const std::string& description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description.c_str());
}

void expect_eq(const std::string& actual, const std::string& expected,
               const std::string& description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: [%s]\n  actual:   [%s]\n",
               description.c_str(), expected.c_str(), actual.c_str());
}

void expect_eq_int(int actual, int expected, const std::string& description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %d\n  actual:   %d\n",
               description.c_str(), expected, actual);
}

std::string asset_name(const std::vector<molink::update::asset>& assets,
                       int index) {
  if (index < 0 || index >= static_cast<int>(assets.size())) return "<none>";
  return assets[static_cast<std::size_t>(index)].name;
}

std::string read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::string();
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

void test_version_compare() {
  using molink::update::compare_versions;
  using molink::update::is_newer;
  using molink::update::normalize_version;

  expect_eq_int(compare_versions("1.2.4", "1.2.3"), 1,
                "a newer patch compares higher");
  expect_eq_int(compare_versions("1.2.2", "1.2.3"), -1,
                "an older patch compares lower");
  expect_eq_int(compare_versions("v1.2.3", "1.2.3"), 0,
                "a leading v is accepted");
  expect_eq_int(compare_versions("1.3.0", "1.2.99"), 1,
                "minor beats patch");
  expect_eq_int(compare_versions("2.0.0", "1.99.99"), 1,
                "major beats minor");
  expect_eq_int(compare_versions("1.2.3-rc1", "1.2.3"), -1,
                "a pre-release sorts before the release");
  expect_eq_int(compare_versions("1.2.3", "1.2.3-rc1"), 1,
                "the release sorts after its pre-release");
  expect_eq_int(compare_versions("1.02.3", "1.2.3"), 0,
                "leading zeroes do not change the number");
  expect_eq_int(compare_versions("1.2", "1.2.0"), 0,
                "missing components count as zero");
  expect(is_newer("1.2.4", "1.2.3"), "is_newer on a later release");
  expect(!is_newer("1.2.3", "1.2.3"), "is_newer is false on equality");
  expect(!is_newer("1.2.2", "1.2.3"), "is_newer is false on an older tag");
  expect_eq(normalize_version("v1.2.3"), "1.2.3", "normalize strips v");
  expect_eq(normalize_version("V1.2.3"), "1.2.3",
            "normalize strips an uppercase V");
}

void test_release_json() {
  std::string path = MOLINK_UPDATE_TEST_DATA_DIR;
  path += "/github_release_9.9.9.json";
  const std::string json = read_file(path);
  expect(!json.empty(), "the fake release JSON is readable");

  std::string tag;
  std::vector<molink::update::asset> assets;
  std::string error;
  expect(molink::update::parse_release_json(json, tag, assets, error),
         "the fake release parses");
  expect_eq(tag, "v9.9.9", "tag_name is parsed");
  expect_eq_int(static_cast<int>(assets.size()), 11,
                "every published asset is parsed");
  expect(assets[0].url.find("moLink-9.9.9-setup-x64.exe") != std::string::npos,
         "browser_download_url is parsed");
  expect_eq(assets[0].api_url,
            "https://api.github.com/repos/Antruly/molink/releases/assets/1111111",
            "the API asset URL is parsed");
  expect_eq(molink::update::download_url(assets[0]),
            "https://api.github.com/repos/Antruly/molink/releases/assets/1111111",
            "the download prefers the API asset endpoint");
  expect_eq(assets[1].api_url, "",
            "an asset without url keeps an empty api_url");
  expect_eq(molink::update::download_url(assets[1]), assets[1].url,
            "the browser URL is the fallback");
  expect(assets[0].size == 104857601ull, "size is parsed");
  expect_eq(assets[0].digest,
            "sha256:1111111111111111111111111111111111111111111111111111111111111111",
            "digest is parsed");
  expect_eq(assets[8].digest, "", "a null digest stays empty");

  std::vector<molink::update::asset> none;
  std::string bad_tag;
  expect(!molink::update::parse_release_json("not json", bad_tag, none, error),
         "malformed JSON is rejected");
  expect(!molink::update::parse_release_json("{\"assets\":[]}", bad_tag, none,
                                             error),
         "a release without tag_name is rejected");
}

void test_asset_selection() {
  std::string path = MOLINK_UPDATE_TEST_DATA_DIR;
  path += "/github_release_9.9.9.json";
  std::string tag;
  std::vector<molink::update::asset> assets;
  std::string error;
  expect(molink::update::parse_release_json(read_file(path), tag, assets,
                                            error),
         "asset selection fixture parses");
  using molink::update::install_form;
  using molink::update::select_asset;

  const int appimage =
      select_asset(assets, install_form::appimage, "x64");
  expect_eq(asset_name(assets, appimage), "moLink-9.9.9-x86_64.AppImage",
            "AppImage install picks the x86_64 AppImage");

  const int deb = select_asset(assets, install_form::deb, "x64");
  expect_eq(asset_name(assets, deb), "molink_9.9.9_amd64.deb",
            "deb install picks the amd64 package");

  const int rpm = select_asset(assets, install_form::rpm, "x64");
  expect_eq(asset_name(assets, rpm), "molink-9.9.9-1.x86_64.rpm",
            "rpm install picks the x86_64 package");

  const int setup =
      select_asset(assets, install_form::windows_setup, "x64");
  expect_eq(asset_name(assets, setup), "moLink-9.9.9-setup-x64.exe",
            "an installed x64 WebView2 build picks the plain setup");

  const int native_setup =
      select_asset(assets, install_form::windows_setup, "x64", true);
  expect_eq(asset_name(assets, native_setup),
            "moLink-9.9.9-native-setup-x64.exe",
            "an installed x64 native shell picks the native setup");

  const int setup_x86 =
      select_asset(assets, install_form::windows_setup, "x86");
  expect_eq(asset_name(assets, setup_x86),
            "moLink-9.9.9-native-setup-x86.exe",
            "an x86 install picks the Win7/x86 setup");

  const int portable =
      select_asset(assets, install_form::windows_portable, "x64");
  expect_eq(asset_name(assets, portable),
            "moLink-9.9.9-portable-x64.exe",
            "a portable x64 install picks the portable exe");

  const int native_portable =
      select_asset(assets, install_form::windows_portable, "x64", true);
  expect_eq(asset_name(assets, native_portable),
            "moLink-9.9.9-native-portable-x64.exe",
            "a native portable x64 install picks the native portable exe");

  const int portable_x86 =
      select_asset(assets, install_form::windows_portable, "x86");
  expect_eq(asset_name(assets, portable_x86),
            "moLink-9.9.9-native-portable-x86.zip",
            "a portable x86 install picks the x86 zip");

  const int apk = select_asset(assets, install_form::android_apk, "arm64");
  expect_eq(asset_name(assets, apk), "moLink-9.9.9-android.apk",
            "Android picks the APK");

  const int dmg = select_asset(assets, install_form::macos_dmg, "arm64");
  expect_eq(asset_name(assets, dmg), "moLink-9.9.9-arm64.dmg",
            "macOS picks the arm64 dmg");

  expect_eq_int(select_asset(assets, install_form::unknown, "x64"), -1,
                "an unknown install form selects nothing");
  expect_eq_int(select_asset({}, install_form::deb, "x64"), -1,
                "an empty asset list selects nothing");
}

void test_native_setup_selection() {
  // The same rule with only the two x64 setups present: the flag, not the
  // asset order, decides which shell gets replaced.
  using molink::update::asset;
  using molink::update::install_form;
  using molink::update::select_asset;
  std::vector<asset> assets = {
      {"moLink-9.9.9-setup-x64.exe", "u1", 1, ""},
      {"moLink-9.9.9-native-setup-x64.exe", "u2", 1, ""},
  };
  expect_eq(asset_name(assets, select_asset(assets, install_form::windows_setup,
                                            "x64", true)),
            "moLink-9.9.9-native-setup-x64.exe",
            "the native flag picks the native setup");
  expect_eq(asset_name(assets, select_asset(assets, install_form::windows_setup,
                                            "x64", false)),
            "moLink-9.9.9-setup-x64.exe",
            "without the flag the plain setup is picked");
}

void test_detect_form() {
  using molink::update::detect_form;
  using molink::update::install_form;
  using molink::update::platform_kind;
  using molink::update::runtime_environment;

  runtime_environment env;
  env.platform = platform_kind::linux_os;
  env.appimage = true;
  expect(detect_form(env) == install_form::appimage, "APPIMAGE detects appimage");

  env = {};
  env.platform = platform_kind::linux_os;
  env.deb = true;
  expect(detect_form(env) == install_form::deb, "dpkg detects deb");

  env = {};
  env.platform = platform_kind::linux_os;
  env.rpm = true;
  expect(detect_form(env) == install_form::rpm, "rpm detects rpm");

  env = {};
  env.platform = platform_kind::windows_os;
  expect(detect_form(env) == install_form::windows_setup,
         "Windows without the portable marker is an installed copy");

  env.windows_portable = true;
  expect(detect_form(env) == install_form::windows_portable,
         "the portable marker selects the portable form");

  env = {};
  env.platform = platform_kind::android_os;
  expect(detect_form(env) == install_form::android_apk,
         "Android selects the APK");

  env = {};
  env.platform = platform_kind::macos_os;
  expect(detect_form(env) == install_form::macos_dmg, "macOS selects the dmg");

  env = {};
  expect(detect_form(env) == install_form::unknown,
         "an unknown platform has no install form");
}

void test_digest() {
  using molink::update::digest_matches;
  // SHA-256("abc"), from FIPS 180-4 examples.
  const std::string abc =
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  const std::string actual = molink::sha256_hex("abc");
  expect_eq(actual, abc, "the SHA-256 helper matches the published vector");
  expect(digest_matches("sha256:" + abc, actual),
         "a matching sha256: digest passes");
  expect(digest_matches(abc, actual), "a bare hex digest passes");
  expect(digest_matches("sha256:" + std::string(64, 'A'), actual) == false,
         "a different digest fails");
  expect(digest_matches("sha256:deadbeef", actual) == false,
         "a truncated digest fails");
  expect(digest_matches("sha512:" + std::string(128, 'a'), actual) == false,
         "an unsupported algorithm fails closed");
  expect(digest_matches("md5:" + std::string(32, 'a'), actual) == false,
         "md5 is not accepted");
  expect(digest_matches("", actual) == false,
         "an absent digest never silently verifies");
}

void test_installer_commands() {
  using molink::update::install_form;
  using molink::update::installer_command;
  using molink::update::is_privilege_cancel;

  const std::vector<std::string> deb =
      installer_command(install_form::deb, "/tmp/molink.deb");
  expect_eq_int(static_cast<int>(deb.size()), 4, "deb command has four parts");
  expect_eq(deb[0], "pkexec", "deb install goes through pkexec");
  expect_eq(deb[1], "dpkg", "deb install uses dpkg");
  expect_eq(deb[2], "-i", "deb install passes -i");
  expect_eq(deb[3], "/tmp/molink.deb", "deb install names the file");

  const std::vector<std::string> rpm =
      installer_command(install_form::rpm, "/tmp/molink.rpm");
  expect_eq_int(static_cast<int>(rpm.size()), 5, "rpm command has five parts");
  expect_eq(rpm[1], "rpm", "rpm install uses rpm");
  expect_eq(rpm[2], "-U", "rpm install uses -U");
  expect_eq(rpm[3], "--replacepkgs", "rpm install replaces the old package");

  const std::vector<std::string> setup =
      installer_command(install_form::windows_setup, "C:\\Temp\\setup.exe");
  expect_eq_int(static_cast<int>(setup.size()), 5,
                "the Windows setup command has the exe and four switches");
  expect_eq(setup[0], "C:\\Temp\\setup.exe", "the setup exe comes first");
  expect_eq(setup[1], "/VERYSILENT", "Inno runs very silently");
  expect_eq(setup[2], "/SUPPRESSMSGBOXES", "Inno suppresses message boxes");
  expect_eq(setup[3], "/NORESTART", "Inno does not reboot; we relaunch");
  expect_eq(setup[4], "/NOCANCEL", "Inno cannot be cancelled midway");
  expect(installer_command(install_form::appimage, "/tmp/x").empty(),
         "AppImage install has no external command");
  expect(installer_command(install_form::windows_portable, "x").empty(),
         "portable install has no external command");

  expect(is_privilege_cancel(126), "pkexec dismissal (126) is a privilege stop");
  expect(is_privilege_cancel(127), "missing pkexec (127) is a privilege stop");
  expect(!is_privilege_cancel(0), "success is not a privilege stop");
  expect(!is_privilege_cancel(1), "a package error is not a privilege stop");
}

void test_portable_batch() {
  using molink::update::portable_batch;

  const std::string zip = portable_batch(
      4242, "C:\\Temp\\moLink-9.9.9-native-portable-x86.zip",
      "C:\\Users\\me\\moLink", "moLink-native.exe");
  expect(zip.find("PID eq 4242") != std::string::npos,
         "the helper waits for the current pid");
  expect(zip.find("Expand-Archive") != std::string::npos,
         "the zip helper expands the archive");
  expect(zip.find("-DestinationPath 'C:\\Users\\me\\moLink'") != std::string::npos,
         "the zip helper expands into the install folder");
  expect(zip.find("start \"\" \"C:\\Users\\me\\moLink\\moLink-native.exe\"") !=
             std::string::npos,
         "the zip helper starts the extracted exe");
  expect(zip.find("del \"%~f0\"") != std::string::npos,
         "the helper deletes itself");

  const std::string exe = portable_batch(
      7, "C:\\Temp\\moLink-9.9.9-portable-x64.exe", "C:\\Users\\me\\moLink",
      "moLink.exe");
  expect(exe.find("start \"\" \"C:\\Temp\\moLink-9.9.9-portable-x64.exe\"") !=
             std::string::npos,
         "the single-file portable is launched after the pid exits");
  expect(exe.find("Expand-Archive") == std::string::npos,
         "the single-file portable does not try to unzip");

  const std::string with_parent = portable_batch(
      7, "C:\\Temp\\moLink-9.9.9-portable-x64.exe", "C:\\Users\\me\\moLink",
      "moLink.exe", 99);
  expect(with_parent.find("PID eq 99") != std::string::npos,
         "the helper also waits for the shell that holds the portable exe");
}

void test_restart_target() {
  using molink::update::install_form;
  using molink::update::restart_target;

  expect_eq(restart_target(install_form::appimage, "/opt/molink/bin/molink-core",
                           "/home/me/moLink.AppImage", false),
            "/home/me/moLink.AppImage",
            "AppImage restarts the image, not the inner core");
  expect_eq(restart_target(install_form::deb, "/opt/molink/bin/molink-core", "",
                           false),
            "/opt/molink/bin/moLink",
            "a package install restarts the sibling shell");
  expect_eq(restart_target(install_form::windows_setup,
                           "C:\\Program Files\\moLink\\molink-core.exe", "", true),
            "C:\\Program Files\\moLink/moLink-native.exe",
            "a native Windows install restarts moLink-native.exe");
  expect(restart_target(install_form::deb, "", "", false).empty(),
         "an empty core path has no restart target");
}

void test_state_machine() {
  using molink::transition_allowed;
  using molink::update_phase;
  expect(transition_allowed(update_phase::idle, update_phase::checking),
         "idle -> checking starts a check");
  expect(transition_allowed(update_phase::checking, update_phase::idle),
         "checking -> idle means no update was found");
  expect(transition_allowed(update_phase::checking, update_phase::downloading),
         "checking -> downloading starts an install");
  expect(transition_allowed(update_phase::downloading, update_phase::verifying),
         "downloading -> verifying");
  expect(transition_allowed(update_phase::verifying, update_phase::installing),
         "verifying -> installing");
  expect(transition_allowed(update_phase::installing, update_phase::done),
         "installing -> done");
  expect(transition_allowed(update_phase::installing,
                            update_phase::needs_restart),
         "installing -> needs_restart");
  expect(transition_allowed(update_phase::downloading, update_phase::error),
         "a download failure reaches error");
  expect(transition_allowed(update_phase::installing,
                            update_phase::needs_privilege),
         "a cancelled pkexec reaches needs_privilege");
  expect(!transition_allowed(update_phase::idle, update_phase::done),
         "idle does not jump straight to done");
  expect(!transition_allowed(update_phase::verifying, update_phase::downloading),
         "verifying never goes back to downloading");
  expect_eq(molink::update_phase_name(update_phase::needs_privilege),
            "needs_privilege", "phase names are stable for the API");
}

}  // namespace

int main() {
  test_version_compare();
  test_release_json();
  test_asset_selection();
  test_native_setup_selection();
  test_detect_form();
  test_digest();
  test_installer_commands();
  test_portable_batch();
  test_restart_target();
  test_state_machine();
  std::printf("update_logic: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
