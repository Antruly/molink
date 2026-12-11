import assert from 'node:assert/strict'
import test from 'node:test'

import { kRetryLadderMs, retryDelayMs } from '../src/lib/connect-retry.ts'

test('the first retry is immediate', () => {
  assert.equal(retryDelayMs(0), 0)
})

test('the ladder backs off instead of hammering the host', () => {
  const gaps = kRetryLadderMs.slice(1)
  for (let i = 1; i < gaps.length; i += 1) {
    assert.ok(gaps[i] > gaps[i - 1], `gap ${i} grows (${gaps[i - 1]} -> ${gaps[i]})`)
  }
})

test('the ladder covers a short host restart inside the download stall window', () => {
  // The file panel re-arms its 30 s stall timer while the socket is down.
  // Every rung before the slow loop has to fire inside that window, or a
  // half-done transfer is marked stale before the reconnect can resume it.
  const total = kRetryLadderMs.reduce((sum, delay) => sum + delay, 0)
  assert.ok(kRetryLadderMs.length >= 5, 'at least five fast attempts')
  assert.ok(total < 30_000, `fast retries total ${total} ms, under the 30 s stall`)
})

test('the ladder is spent after the last rung', () => {
  assert.equal(retryDelayMs(kRetryLadderMs.length), null)
  assert.equal(retryDelayMs(-1), null)
  assert.equal(retryDelayMs(1.5), null)
})
