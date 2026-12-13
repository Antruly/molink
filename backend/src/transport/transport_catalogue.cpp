#include "transport/transport_catalogue.h"

namespace molink {
namespace transport_catalogue {

bool webtransport_available(webtransport_state state) {
  return state == webtransport_state::listening_with_settings;
}

const char* webtransport_note(webtransport_state state) {
  switch (state) {
    case webtransport_state::listening_with_settings:
      // The port and the short-lived certificate are in `ports` and `welcome`;
      // this entry only carries the transport itself.
      return "browser WebTransport (HTTP/3 :protocol = webtransport)";
    case webtransport_state::listening_without_settings:
      // The exact shape that cost a week: the endpoint accepts sessions, the
      // page still dies on `ready`, and nothing is logged on this side.
      return "listener is up but this build does not advertise WebTransport in "
             "HTTP/3 SETTINGS, so browsers refuse the handshake";
    case webtransport_state::not_listening:
      return "h3 WebTransport endpoint is not listening";
  }
  return "unknown";
}

}  // namespace transport_catalogue
}  // namespace molink
