import assert from 'node:assert/strict'
import test from 'node:test'
import {
  ConnectWatchdog,
  kRelayJoinDeadlineMs,
  kWatchdogMessages,
  watchdogMessage,
} from './connect-watchdog.ts'

test('relay progress extends the handshake deadline', async () => {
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

test('a welcome removes the only deadline; no-picture is a waiting state', () => {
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
  }
  const fired = []
  const watchdog = new ConnectWatchdog((kind) => fired.push(kind), timers)
  watchdog.armHandshake()
  watchdog.noteWelcome()
  assert.equal(pending.size, 0)
  assert.deepEqual(fired, [])
})

test('the handshake message names the 12 s timeout', () => {
  assert.equal(watchdogMessage('handshake'), kWatchdogMessages.handshake)
  assert.match(kWatchdogMessages.handshake, /12 秒/)
  assert.match(kWatchdogMessages.handshake, /端口|验证码/)
})
