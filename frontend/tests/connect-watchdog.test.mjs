import assert from 'node:assert/strict'
import test from 'node:test'
import {
  ConnectWatchdog,
  kHandshakeDeadlineMs,
  kRelayJoinDeadlineMs,
  kWatchdogMessages,
  watchdogMessage,
} from '../src/lib/connect-watchdog.ts'

function fakeTimers() {
  let next = 1
  const pending = new Map()
  return {
    set(callback, ms) {
      const id = next++
      pending.set(id, { callback, ms })
      return id
    },
    clear(handle) {
      pending.delete(handle)
    },
    fire() {
      assert.equal(pending.size, 1, 'exactly one timer armed')
      const [id, timer] = [...pending.entries()][0]
      pending.delete(id)
      timer.callback()
      return timer.ms
    },
    get size() {
      return pending.size
    },
  }
}

test('a socket with no welcome reports the handshake deadline', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  const ms = timers.fire()
  assert.equal(ms, kHandshakeDeadlineMs)
  assert.deepEqual(fired, ['handshake'])
  assert.match(kWatchdogMessages.handshake, /12 秒/)
})

test('a welcome retires the handshake deadline and waits for a picture forever', () => {
  // A host may be paused, locked or switching encoders after the welcome:
  // waiting for the first picture must never turn into a connect failure.
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteWelcome()
  assert.equal(timers.size, 0)
  assert.deepEqual(fired, [])
})

test('clear() leaves nothing armed across reconnects', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.clear()
  assert.equal(timers.size, 0)
  watchdog.armHandshake()
  assert.equal(timers.size, 1)
  assert.deepEqual(fired, [])
})

test('relay progress extends the handshake deadline to 45 seconds', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteRelayProgress()
  assert.equal(fired.length, 0)
  const ms = timers.fire()
  assert.equal(ms, kRelayJoinDeadlineMs)
  assert.equal(ms, 45000)
  assert.deepEqual(fired, ['handshake'])
})

test('relay progress after welcome does not arm a deadline', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.noteWelcome()
  watchdog.noteRelayProgress()
  assert.equal(timers.size, 0)
  assert.deepEqual(fired, [])
})

test('the message tells the user what to check', () => {
  assert.equal(watchdogMessage('handshake'), kWatchdogMessages.handshake)
  assert.match(kWatchdogMessages.handshake, /端口|验证码/)
})
