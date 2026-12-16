import assert from 'node:assert/strict'
import test from 'node:test'
import {
  kWatchdogMessages,
  watchdogMessage,
} from './connect-watchdog.ts'

test('relay progress extends the handshake deadline', async () => {
  const { ConnectWatchdog, kRelayJoinDeadlineMs } = await import(
    './connect-watchdog.ts'
  )
  let next = 1
  const pending = new Map()
  const timers = {
    set(callback, ms) {
      const id = next++
      pending.set(id, { callback, ms })
      return id
    },
    clear(handle) {
      pending.delete(handle)
    },
    fire() {
      const [id, timer] = [...pending.entries()][0]
      pending.delete(id)
      timer.callback()
      return timer.ms
    },
  }
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteRelayProgress()
  assert.equal(timers.fire(), kRelayJoinDeadlineMs)
  assert.deepEqual(fired, ['handshake'])
})

// The host states why it is not capturing in the welcome. A viewer that never
// gets a picture must show that reason: "locked, not allowed, or busy" is a
// guess, and on a host started with --no-capture two of the three are wrong.

test('first-frame banner keeps its general wording without a host note', () => {
  assert.equal(watchdogMessage('first-frame'), kWatchdogMessages['first-frame'])
  assert.equal(
    watchdogMessage('first-frame', '   '),
    kWatchdogMessages['first-frame'],
  )
})

test('the host reason replaces the guess', () => {
  assert.equal(
    watchdogMessage('first-frame', 'capture disabled by configuration'),
    '已连上主机但 12 秒没有画面：capture disabled by configuration',
  )
  assert.equal(
    watchdogMessage(
      'first-frame',
      '  screen recording permission is not granted (macos)  ',
    ),
    '已连上主机但 12 秒没有画面：screen recording permission is not granted (macos)',
  )
})

test('the handshake deadline never takes a capture note', () => {
  assert.equal(
    watchdogMessage('handshake', 'capture disabled by configuration'),
    kWatchdogMessages.handshake,
  )
})
