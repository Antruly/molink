#pragma once

namespace molink {
namespace transport_catalogue {

/// What a browser would find at the WebTransport endpoint. Two independent
/// conditions decide it, and they come from different places:
///
///   * the h3 endpoint is listening -- runtime, one socket, may move between
///     loopback and the configured bind address while the host runs;
///   * this build advertises WebTransport in its HTTP/3 SETTINGS -- compile
///     time, `set_webtransport_max_sessions()` on the h3 connection.
///
/// The second one is not optional for browsers: draft-ietf-webtrans-http3 §3.1
/// forbids sending the `:protocol = webtransport` extended CONNECT before that
/// setting arrives, and Chrome answers `ready` with
/// `net::ERR_METHOD_NOT_SUPPORTED` when it never does -- the host then sees no
/// CONNECT at all and its log stays empty. A catalogue entry that reported only
/// "the listener is up" would promise something no browser can use, so the two
/// states are kept apart here instead of collapsing into one boolean at the
/// call site.
enum class webtransport_state {
  not_listening,
  listening_without_settings,
  listening_with_settings,
};

/// True only when a browser can complete the handshake, which takes both
/// halves. Native peers that already know the port are unaffected by this flag;
/// it is the browser advertisement that depends on it.
bool webtransport_available(webtransport_state state);

/// One line for `/api/transports`, naming the missing half when there is one.
/// Same shape as the other entries' notes: a person reading the response should
/// not have to know which half of the condition failed.
const char* webtransport_note(webtransport_state state);

}  // namespace transport_catalogue
}  // namespace molink
