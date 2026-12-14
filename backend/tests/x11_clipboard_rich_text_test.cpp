// X11 rich-text clipboard: the host side has to publish `text/html` next to
// the plain text, and read it back when the owner is another application.
//
// The test drives the real selection, so it replaces the developer's clipboard
// and is gated on MOLINK_X11_CLIPBOARD_TEST=1 exactly like the file and PRIMARY
// tests. It runs as the "other application" itself: first against the service
// (write path), then as the selection owner (read path).
#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <poll.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "clipboard/clipboard.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* message) {
  ++checks;
  if (value) return;
  ++failures;
  std::printf("FAIL: %s\n", message);
}

void expect_eq(const std::string& actual, const std::string& expected,
               const char* message) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::printf("FAIL: %s\n  expected: %s\n  actual:   %s\n", message,
              expected.c_str(), actual.c_str());
}

/// Ask the current CLIPBOARD owner for `target` and return the property bytes.
std::string read_target(Display* display, Window window, Atom clipboard,
                        Atom target, Atom property, int timeout_ms = 1000) {
  XDeleteProperty(display, window, property);
  XConvertSelection(display, clipboard, target, property, window, CurrentTime);
  XFlush(display);
  const int fd = ConnectionNumber(display);
  const int attempts = timeout_ms / 100 + 1;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    while (XPending(display) > 0) {
      XEvent event;
      XNextEvent(display, &event);
      if (event.type != SelectionNotify ||
          event.xselection.selection != clipboard) {
        continue;
      }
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

/// TARGETS is a 32-bit atom list, so it needs its own reader.
std::vector<Atom> read_targets(Display* display, Window window, Atom clipboard,
                               Atom targets, Atom property,
                               int timeout_ms = 1000) {
  std::vector<Atom> out;
  XDeleteProperty(display, window, property);
  XConvertSelection(display, clipboard, targets, property, window, CurrentTime);
  XFlush(display);
  const int fd = ConnectionNumber(display);
  const int attempts = timeout_ms / 100 + 1;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    while (XPending(display) > 0) {
      XEvent event;
      XNextEvent(display, &event);
      if (event.type != SelectionNotify ||
          event.xselection.selection != clipboard) {
        continue;
      }
      if (event.xselection.property == None) return out;
      Atom type = None;
      int format = 0;
      unsigned long items = 0;
      unsigned long after = 0;
      unsigned char* data = nullptr;
      if (XGetWindowProperty(display, window, property, 0, 0x1fffffff, False,
                             AnyPropertyType, &type, &format, &items, &after,
                             &data) != Success) {
        return out;
      }
      if (data != nullptr && format == 32) {
        const Atom* atoms = reinterpret_cast<const Atom*>(data);
        out.assign(atoms, atoms + items);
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
  return out;
}

bool contains(const std::vector<Atom>& atoms, Atom value) {
  for (Atom atom : atoms) {
    if (atom == value) return true;
  }
  return false;
}

/// What the test publishes while it pretends to be another application.
struct served {
  std::string text;
  std::string html;
};

/// Answer one SelectionRequest the way a browser or word processor does:
/// TARGETS lists both flavours, UTF8_STRING carries the text, text/html the
/// fragment. With no html, `text/html` is simply absent.
void answer(Display* display, XSelectionRequestEvent& request, Atom clipboard,
            Atom targets, Atom utf8, Atom html, const served& value) {
  XSelectionEvent notify;
  std::memset(&notify, 0, sizeof(notify));
  notify.type = SelectionNotify;
  notify.display = request.display;
  notify.requestor = request.requestor;
  notify.selection = request.selection;
  notify.target = request.target;
  notify.time = request.time;
  notify.property = None;
  if (request.selection != clipboard) {
    XSendEvent(display, request.requestor, False, NoEventMask,
               reinterpret_cast<XEvent*>(&notify));
    XFlush(display);
    return;
  }
  const Atom property =
      request.property != None ? request.property : request.target;
  if (request.target == targets) {
    Atom supported[5];
    int count = 0;
    supported[count++] = targets;
    supported[count++] = utf8;
    supported[count++] = XA_STRING;
    if (!value.html.empty()) supported[count++] = html;
    XChangeProperty(display, request.requestor, property, XA_ATOM, 32,
                    PropModeReplace,
                    reinterpret_cast<const unsigned char*>(supported), count);
    notify.property = property;
  } else if (request.target == utf8 || request.target == XA_STRING) {
    const Atom type = request.target == XA_STRING ? XA_STRING : utf8;
    XChangeProperty(
        display, request.requestor, property, type, 8, PropModeReplace,
        reinterpret_cast<const unsigned char*>(value.text.data()),
        static_cast<int>(value.text.size()));
    notify.property = property;
  } else if (request.target == html && !value.html.empty()) {
    XChangeProperty(
        display, request.requestor, property, html, 8, PropModeReplace,
        reinterpret_cast<const unsigned char*>(value.html.data()),
        static_cast<int>(value.html.size()));
    notify.property = property;
  }
  XSendEvent(display, request.requestor, False, NoEventMask,
             reinterpret_cast<XEvent*>(&notify));
  XFlush(display);
}

/// Run `service->request_rich_text` while answering the requests it sends to
/// this process, then return what came back.
molink::clipboard_rich_text request_rich(
    molink::clipboard_service& service, Display* display, Window window,
    Atom clipboard, Atom targets, Atom utf8, Atom html, const served& value,
    int timeout_ms) {
  auto promise = std::make_shared<std::promise<molink::clipboard_rich_text>>();
  std::future<molink::clipboard_rich_text> future = promise->get_future();
  service.request_rich_text([promise](molink::clipboard_rich_text got) {
    try {
      promise->set_value(std::move(got));
    } catch (...) {
      // Already satisfied or abandoned; nothing to do.
    }
  });
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  const int fd = ConnectionNumber(display);
  while (std::chrono::steady_clock::now() < deadline) {
    if (future.wait_for(std::chrono::milliseconds(0)) ==
        std::future_status::ready) {
      return future.get();
    }
    while (XPending(display) > 0) {
      XEvent event;
      XNextEvent(display, &event);
      if (event.type == SelectionRequest) {
        answer(display, event.xselectionrequest, clipboard, targets, utf8, html,
               value);
      }
    }
    struct pollfd descriptor;
    descriptor.fd = fd;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    ::poll(&descriptor, 1, 50);
  }
  return molink::clipboard_rich_text{};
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
  const Atom targets = XInternAtom(display, "TARGETS", False);
  const Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
  const Atom html = XInternAtom(display, "text/html", False);
  const Atom property = XInternAtom(display, "MOLINK_TEST_SELECTION", False);
  const Window window =
      XCreateSimpleWindow(display, DefaultRootWindow(display), -10, -10, 1, 1,
                          0, 0, 0);

  expect(service->supports_rich_text(), "the X11 backend advertises rich text");

  // Write path: publish text + html, then read both targets back the way a
  // rich editor and a plain editor would.
  const std::string rich_text = "molink rich text";
  const std::string rich_html =
      "<p><b>molink</b> <i>rich</i> text</p>";
  service->set_rich_text(rich_text, rich_html);
  std::vector<Atom> advertised;
  for (int attempt = 0; attempt < 15; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    advertised = read_targets(display, window, clipboard, targets, property, 300);
    if (contains(advertised, html)) break;
  }
  expect(contains(advertised, html), "TARGETS advertises text/html");
  expect(contains(advertised, utf8), "TARGETS still advertises UTF8_STRING");
  expect_eq(read_target(display, window, clipboard, html, property), rich_html,
            "text/html returns the published fragment");
  expect_eq(read_target(display, window, clipboard, utf8, property), rich_text,
            "UTF8_STRING returns the plain text");

  // A plain copy must not keep advertising the previous fragment.
  service->set_text("plain only");
  std::string plain;
  for (int attempt = 0; attempt < 15; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    plain = read_target(display, window, clipboard, utf8, property, 300);
    if (plain == "plain only") break;
  }
  expect_eq(plain, "plain only", "set_text still publishes the text");
  advertised = read_targets(display, window, clipboard, targets, property);
  expect(!contains(advertised, html),
         "a plain copy no longer advertises text/html");
  expect_eq(read_target(display, window, clipboard, html, property),
            std::string(), "text/html is empty after a plain copy");

  // Read path: this process owns the selection and publishes both flavours,
  // so a single `clipboard` get has to bring text and html back.
  served value;
  value.text = "external rich copy";
  value.html = "<span style=\"color:red\">external rich copy</span>";
  XSetSelectionOwner(display, clipboard, window, CurrentTime);
  XFlush(display);
  expect(XGetSelectionOwner(display, clipboard) == window,
         "the test window owns CLIPBOARD for the read path");
  molink::clipboard_rich_text got =
      request_rich(*service, display, window, clipboard, targets, utf8, html,
                   value, 6000);
  expect_eq(got.text, value.text, "rich read returns the text half");
  expect_eq(got.html, value.html, "rich read returns the html half");

  // An owner with text only: the same call must answer with text and no html
  // instead of waiting for the full timeout.
  value.html.clear();
  XSetSelectionOwner(display, clipboard, window, CurrentTime);
  XFlush(display);
  got = request_rich(*service, display, window, clipboard, targets, utf8, html,
                     value, 6000);
  expect_eq(got.text, value.text, "plain owner still answers the text half");
  expect_eq(got.html, std::string(), "plain owner answers with empty html");

  XDestroyWindow(display, window);
  XCloseDisplay(display);
  std::printf("%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
