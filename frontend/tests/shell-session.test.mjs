import assert from 'node:assert/strict'
import test from 'node:test'
import {
  ShellSessionNotifier,
  nativeSessionBridge,
  normalizeShellEndReason,
} from '../src/lib/shell-session.ts'

function shellTarget() {
  const calls = []
  const target = {
    MolinkSession: {
      ended(reason) {
        calls.push(`ended:${reason}`)
      },
      hostName(name) {
        calls.push(`host:${name}`)
      },
    },
  }
  return { target, calls }
}

test('only the four wire reasons are accepted', () => {
  assert.equal(normalizeShellEndReason('close'), 'close')
  assert.equal(normalizeShellEndReason(' Unauthorized '), 'unauthorized')
  assert.equal(normalizeShellEndReason('gave_up'), 'gave_up')
  assert.equal(normalizeShellEndReason('user'), 'user')
  for (const raw of ['', 'disconnected', 'connecting', 'retry', 'closed',
                     undefined, null, 42, {}]) {
    assert.equal(normalizeShellEndReason(raw), null, String(raw))
  }
})

test('a missing bridge is a no-op, not a crash', () => {
  assert.equal(nativeSessionBridge({}), null)
  assert.equal(nativeSessionBridge({ MolinkSession: {} }), null)
  const notifier = new ShellSessionNotifier(() => ({}))
  assert.equal(notifier.notifyEnded('close'), null)
  assert.equal(notifier.notifyHostName('PC'), null)
})

test('ended reaches the shell exactly once', () => {
  const { target, calls } = shellTarget()
  const notifier = new ShellSessionNotifier(() => target)
  assert.equal(notifier.notifyEnded('unauthorized'), 'unauthorized')
  // A second close/error path must not stop the service again.
  assert.equal(notifier.notifyEnded('close'), null)
  assert.equal(notifier.notifyEnded('user'), null)
  assert.deepEqual(calls, ['ended:unauthorized'])
  assert.equal(notifier.hasEnded, true)
})

test('transient disconnects never end the session', () => {
  const { target, calls } = shellTarget()
  const notifier = new ShellSessionNotifier(() => target)
  // These are what a reconnect looks like; only a terminal path may call
  // notifyEnded, and unknown values are refused anyway.
  assert.equal(notifier.notifyEnded('disconnected'), null)
  assert.equal(notifier.notifyEnded('connecting'), null)
  assert.deepEqual(calls, [])
  assert.equal(notifier.hasEnded, false)
})

test('the host name is trimmed, written once, and never blank', () => {
  const { target, calls } = shellTarget()
  const notifier = new ShellSessionNotifier(() => target)
  assert.equal(notifier.notifyHostName('  Office PC  '), 'Office PC')
  // A reconnect reports the same name; do not rewrite the recent row.
  assert.equal(notifier.notifyHostName('Office PC'), null)
  assert.equal(notifier.notifyHostName('   '), null)
  assert.equal(notifier.notifyHostName(undefined), null)
  assert.equal(notifier.notifyHostName('Laptop'), 'Laptop')
  assert.deepEqual(calls, ['host:Office PC', 'host:Laptop'])
})

test('an ended session still records a later name', () => {
  // The shell may stop its service and the page may reconnect in place; the
  // name is independent of the service lifetime.
  const { target, calls } = shellTarget()
  const notifier = new ShellSessionNotifier(() => target)
  notifier.notifyEnded('gave_up')
  assert.equal(notifier.notifyHostName('Desk'), 'Desk')
  assert.deepEqual(calls, ['ended:gave_up', 'host:Desk'])
})

test('a welcome re-arms the one-shot end notification', () => {
  const { target, calls } = shellTarget()
  const notifier = new ShellSessionNotifier(() => target)
  notifier.notifyEnded('gave_up')
  notifier.markLive()
  assert.equal(notifier.hasEnded, false)
  // The reconnected session can end too; the service must be released again
  // if the shell restarted it in the meantime.
  assert.equal(notifier.notifyEnded('close'), 'close')
  assert.deepEqual(calls, ['ended:gave_up', 'ended:close'])
})

test('a bridge that throws does not take the page down', () => {
  const target = {
    MolinkSession: {
      ended() {
        throw new Error('bridge gone')
      },
      hostName() {
        throw new Error('bridge gone')
      },
    },
  }
  const notifier = new ShellSessionNotifier(() => target)
  assert.equal(notifier.notifyEnded('close'), 'close')
  assert.equal(notifier.notifyHostName('PC'), 'PC')
})
