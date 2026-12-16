import assert from 'node:assert/strict'
import test from 'node:test'

import {
  ConnectWatchdog,
  kFirstFrameDeadlineMs,
  kHandshakeDeadlineMs,
  kRelayJoinDeadlineMs,
  kWatchdogMessages,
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
    /// Runs the single armed timer; fails when nothing is armed so a test
    /// cannot silently pass on a watchdog that never started.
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

test('a welcome cancels the handshake deadline', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteWelcome(true)
  assert.equal(fired.length, 0)
  const ms = timers.fire()
  assert.equal(ms, kFirstFrameDeadlineMs)
  assert.deepEqual(fired, ['first-frame'])
})

test('a file/chat session retires the handshake deadline and arms nothing', () => {
  // The files tab has no picture coming, so the welcome is all it can wait
  // for. Leaving the handshake half armed here closed a healthy file session
  // twelve seconds after it connected.
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteWelcome(false)
  assert.equal(timers.size, 0)
  assert.deepEqual(fired, [])
})

test('the first painted frame cancels the first-frame deadline', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteWelcome(true)
  watchdog.noteFrame()
  assert.equal(timers.size, 0)
  assert.deepEqual(fired, [])
})

test('a stale first-frame timer cannot fire after a frame was painted', () => {
  const timers = fakeTimers()
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.noteWelcome(true)
  // Paint without the disarm: the callback must still refuse to report.
  watchdog['painted'] = true
  timers.fire()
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
  watchdog.noteWelcome(false)
  watchdog.noteRelayProgress()
  assert.equal(timers.size, 0)
  assert.deepEqual(fired, [])
})

test('the message tells the user what to check', () => {
  assert.match(kWatchdogMessages['first-frame'], /锁屏|画面/)
  assert.match(kWatchdogMessages.handshake, /端口|验证码/)
})
