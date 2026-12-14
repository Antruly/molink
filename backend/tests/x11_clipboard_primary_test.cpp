// Integration test for PRIMARY selection ownership on the X11 clipboard.
//
// A viewer's copied text has to be pasteable with a middle click on the host,
// which is what every X11 user expects from a local copy. The backend takes
// PRIMARY next to CLIPBOARD for text, keeps serving CLIPBOARD when the host
// user selects something else, takes PRIMARY back on the next remote copy, and
// leaves PRIMARY alone for a file list.
//
// It replaces the developer's selections, so it only runs with
// MOLINK_X11_CLIPBOARD_TEST=1 (same gate as the file clipboard test).
#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <poll.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "clipboard/clipboard.h"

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

/// Ask the owner of `selection` for `target` and return the property bytes.
std::string read_target(Display* display, Window window, Atom selection,
                        Atom target, Atom property, int timeout_ms = 1000) {
  XDeleteProperty(display, window, property);
  XConvertSelection(display, selection, target, property, window, CurrentTime);
  XFlush(display);
  const int fd = ConnectionNumber(display);
  const int attempts = timeout_ms / 100 + 1;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    while (XPending(display) > 0) {
      XEvent event;
      XNextEvent(display, &event);
      // A SelectionRequest only arrives here when this test window owns the
      // selection it is not serving; dropping it is the point of case B.
      if (event.type != SelectionNotify) continue;
      if (event.xselection.selection != selection) continue;
      if (event.xselection.property == None) return std::string();
      Atom type = None;
      int format = 0;
      unsigned long items = 0;
      unsigned long after = 0;
      unsigned char* data = nullptr;
      if (XGetWindowProperty(display, window, property, 0, 0x1fffffff, False,
                             AnyPropertyType, &type, &format, &items, &after,
                             &data) != Success) {
        return std::string();
      }
      std::string out;
      if (data != nullptr && format == 8) {
        out.assign(reinterpret_cast<const char*>(data), items);
      }
      if (data != nullptr) XFree(data);
      return out;
    }
    struct pollfd descriptor;
    descriptor.fd = fd;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    ::poll(&descriptor, 1, 100);
  }
  return std::string();
}

/// TARGETS is a 32-bit atom list, so it cannot go through read_target.
std::vector<Atom> read_targets(Display* display, Window window, Atom selection,
                               Atom property, int timeout_ms = 1000) {
  std::vector<Atom> atoms;
  XDeleteProperty(display, window, property);
  XConvertSelection(display, selection, XInternAtom(display, "TARGETS", False),
                    property, window, CurrentTime);
  XFlush(display);
  const int fd = ConnectionNumber(display);
  const int attempts = timeout_ms / 100 + 1;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    while (XPending(display) > 0) {
      XEvent event;
      XNextEvent(display, &event);
      if (event.type != SelectionNotify) continue;
      if (event.xselection.selection != selection) continue;
      if (event.xselection.property == None) return atoms;
      Atom type = None;
      int format = 0;
      unsigned long items = 0;
      unsigned long after = 0;
      unsigned char* data = nullptr;
      if (XGetWindowProperty(display, window, property, 0, 0x1fffffff, False,
                             AnyPropertyType, &type, &format, &items, &after,
                             &data) != Success) {
        return atoms;
      }
      if (data != nullptr && format == 32) {
        const Atom* list = reinterpret_cast<const Atom*>(data);
        atoms.assign(list, list + items);
      }
      if (data != nullptr) XFree(data);
      return atoms;
    }
    struct pollfd descriptor;
    descriptor.fd = fd;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    ::poll(&descriptor, 1, 100);
  }
  return atoms;
}

bool contains(const std::vector<Atom>& atoms, Atom atom) {
  for (const Atom value : atoms) {
    if (value == atom) return true;
  }
  return false;
}

/// The backend claims its selections on its own thread, so a fresh value is
/// polled for instead of read once.
std::string wait_for(Display* display, Window window, Atom selection,
                     Atom target, Atom property, const std::string& wanted) {
  std::string value;
  for (int attempt = 0; attempt < 15; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    value = read_target(display, window, selection, target, property, 300);
    if (value == wanted) break;
  }
  return value;
}

}  // namespace

int main() {
  if (std::getenv("MOLINK_X11_CLIPBOARD_TEST") == nullptr) {
    std::printf("SKIP: set MOLINK_X11_CLIPBOARD_TEST=1 to replace the clipboard\n");
    return 77;
  }
  Display* display = XOpenDisplay(nullptr);
  if (display == nullptr) {
    std::printf("SKIP: no X display\n");
    return 77;
  }

  std::string error;
  std::unique_ptr<molink::clipboard_service> service =
      molink::make_x11_clipboard(error);
  if (!service) {
    std::printf("SKIP: x11 clipboard unavailable: %s\n", error.c_str());
    return 77;
  }

  const Atom clipboard = XInternAtom(display, "CLIPBOARD", False);
  const Atom primary = XInternAtom(display, "PRIMARY", False);
  const Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
  const Atom uri_list = XInternAtom(display, "text/uri-list", False);
  const Atom property = XInternAtom(display, "MOLINK_TEST_PRIMARY", False);
  const Window window =
      XCreateSimpleWindow(display, DefaultRootWindow(display), -10, -10, 1, 1,
                          0, 0, 0);

  // A: remote text owns both selections and advertises text on PRIMARY.
  const std::string first = "molink primary selection \xe2\x9c\x93";
  service->set_text(first);
  expect(wait_for(display, window, primary, utf8, property, first) == first,
         "PRIMARY serves the text a viewer copied");
  expect(read_target(display, window, clipboard, utf8, property) == first,
         "CLIPBOARD still serves the same text");
  const std::vector<Atom> targets =
      read_targets(display, window, primary, property);
  expect(contains(targets, utf8), "PRIMARY TARGETS includes UTF8_STRING");
  expect(contains(targets, XA_STRING), "PRIMARY TARGETS includes STRING");
  expect(!contains(targets, XInternAtom(display, "image/png", False)),
         "PRIMARY does not advertise images");

  // B: the host user selects text. PRIMARY leaves the backend, CLIPBOARD does
  // not, and the stale value is no longer pasteable with a middle click.
  XSetSelectionOwner(display, primary, window, CurrentTime);
  XFlush(display);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  expect(XGetSelectionOwner(display, primary) == window,
         "the test window holds PRIMARY after the simulated local selection");
  expect(read_target(display, window, primary, utf8, property, 300).empty(),
         "a lost PRIMARY no longer answers with the remote text");
  expect(read_target(display, window, clipboard, utf8, property) == first,
         "CLIPBOARD survives a local PRIMARY change");

  // C: the next remote copy takes PRIMARY back.
  const std::string second = "second copy from the viewer";
  service->set_text(second);
  expect(wait_for(display, window, primary, utf8, property, second) == second,
         "a new remote copy reclaims PRIMARY");
  expect(XGetSelectionOwner(display, primary) != window,
         "PRIMARY owner moved off the test window");

  // D: a file list is CLIPBOARD-only, so PRIMARY is released.
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "molink-x11-primary-test";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  const std::filesystem::path file = dir / "fixture.txt";
  {
    std::ofstream out(file, std::ios::binary);
    out << "clipboard file";
  }
  expect(service->set_files({file.string()}), "set_files accepts a real path");
  const std::string expected = "file://" + file.string();
  std::string uri;
  for (int attempt = 0; attempt < 15; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    uri = read_target(display, window, clipboard, uri_list, property, 300);
    if (uri.find(expected) != std::string::npos) break;
  }
  expect(uri.find(expected) != std::string::npos,
         "CLIPBOARD carries the file list");
  expect(XGetSelectionOwner(display, primary) == None,
         "a file list releases PRIMARY");

  XDestroyWindow(display, window);
  XCloseDisplay(display);
  std::filesystem::remove_all(dir, ec);
  std::printf("%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
