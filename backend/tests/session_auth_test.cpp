// A locked host must name the lock instead of blaming the verification code.
//
// The rule lives in session_auth.h so the WebSocket handler and this test can
// never drift: a remote peer on a locked host is asked for the code, a
// loopback peer is not, and a session token is not allowed to bypass the lock
// (only the code that the person in front of the host can read unlocks it).
#include <cstdio>

#include "lock_state.h"
#include "session_auth.h"

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
  if (condition) return;
  std::fprintf(stderr, "FAIL: %s\n", message);
  ++failures;
}

}  // namespace

int main() {
  using namespace molink;

  lock_state lock(60);

  // A fresh host is unlocked: no code prompt, any accepted credential is good.
  expect(!hello_needs_unlock(&lock, "203.0.113.7"),
         "unlocked host does not ask for the code");
  expect(hello_credential_may_unlock(false, true),
         "unlocked host accepts a token");

  // Lock it the way the idle timer does.
  lock.lock();
  expect(lock.locked(), "lock_state reports locked");

  expect(hello_needs_unlock(&lock, "203.0.113.7"),
         "locked host asks a remote peer for the code");
  expect(!hello_needs_unlock(&lock, "127.0.0.1"),
         "the machine sitting at the host is never locked out");
  // The whole 127/8 block is this machine, and a dual-stack socket spells the
  // same peer as ::ffff:127.x. A hand-written list of exact strings made the
  // aliases look like LAN peers, so a local tool on 127.0.0.2 was asked for a
  // code the person at the host never typed.
  expect(!hello_needs_unlock(&lock, "127.0.0.2"),
         "another loopback alias is still the local machine");
  expect(!hello_needs_unlock(&lock, "::ffff:127.9.8.7"),
         "the v4-mapped spelling of a loopback peer is local too");
  expect(hello_needs_unlock(&lock, "::ffff:192.168.2.112"),
         "a v4-mapped LAN peer still needs the code");
  expect(!hello_needs_unlock(nullptr, "203.0.113.7"),
         "no lock state means no lock gate");

  // A code may unlock; a stale session token may not.
  expect(hello_credential_may_unlock(true, false),
         "a verification code unlocks the host");
  expect(!hello_credential_may_unlock(true, true),
         "a session token does not bypass the lock");
  expect(hello_credential_may_unlock(false, true),
         "tokens stay valid when the host is not locked");

  if (failures == 0) std::printf("ok: session auth\n");
  return failures == 0 ? 0 : 1;
}
