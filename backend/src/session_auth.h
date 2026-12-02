#pragma once

#include <string>

#include "lock_state.h"
#include "util.h"

namespace molink {

/// The security policy for a session hello, kept out of the controller so the
/// WebSocket handler and its tests cannot drift apart.

/// True when this peer must present the verification code before the host
/// accepts a session: the host is locked and the peer is not the machine
/// sitting at the host. The local UI is never locked (see lock_state).
inline bool hello_needs_unlock(const lock_state* lock_state,
                               const std::string& peer_ip) {
  return lock_state != nullptr && lock_state->locked() &&
         !is_loopback_peer(peer_ip);
}

/// Whether a credential that auth_state accepted may complete the login while
/// the host is locked.
///
/// A verification code unlocks the host: it is the secret the person in front
/// of the host can read. A session token does not: a page that kept one from
/// before the idle lock must still ask for the code, otherwise the idle lock
/// could be bypassed by any browser that reconnects. The code path never
/// reports `session_token`, so only the token forms are held back.
inline bool hello_credential_may_unlock(bool needs_unlock,
                                        bool session_token) {
  return !needs_unlock || !session_token;
}

/// The wire error a session hello is answered with when no credential matched.
///
/// A locked host names the lock instead of blaming the code, so the page can
/// show the verification-code form ("the host is locked; enter the code to
/// unlock it") rather than "the code is wrong". Keeping the two apart is what
/// lets the user tell a typo from a locked host. `invalid_token` stays
/// reserved for a code that really is wrong.
struct hello_rejection {
  const char* code;
  const char* message;
  const char* close_reason;
};

inline hello_rejection hello_rejection_for(bool needs_unlock) {
  if (needs_unlock) {
    return {"host_locked",
            "the host is locked; enter the verification code to unlock it",
            "host locked"};
  }
  return {"invalid_token", "the verification code is not valid",
          "invalid token"};
}

}  // namespace molink
