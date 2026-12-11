// Reconnect rules for a pull-driven download (issue #568).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  kResumeMaxAttempts,
  kResumeRetryMs,
  reissueDecision,
} from './download-resume.ts'

function job(overrides = {}) {
  return {
    id: 0,
    received: 411566080,
    finishing: false,
    cancelled: false,
    resumeAttempts: 0,
    requestedAt: 0,
    ...overrides,
  }
}

test('a dropped link waits for the authenticated session, never the bare socket', () => {
  // Socket OPEN but no welcome yet: this is where a `file` message used to
  // race the handshake and get the session closed with 1008.
  assert.equal(reissueDecision(job(), false, 1000), 'wait')
  assert.equal(reissueDecision(job(), true, 1000), 'send')
})

test('a request the host answered is left alone', () => {
  assert.equal(reissueDecision(job({ id: 7 }), true, 1000), 'accepted')
})

test('an unanswered request is retried after the gap, not on every tick', () => {
  const sent = job({ resumeAttempts: 1, requestedAt: 10_000 })
  assert.equal(reissueDecision(sent, true, 10_000 + kResumeRetryMs - 1), 'wait')
  assert.equal(reissueDecision(sent, true, 10_000 + kResumeRetryMs), 'send')
})

test('the attempts are bounded and a settled job stops asking', () => {
  const spent = job({ resumeAttempts: kResumeMaxAttempts, requestedAt: 1 })
  assert.equal(reissueDecision(spent, true, 1_000_000), 'give-up')
  assert.equal(reissueDecision(job({ finishing: true }), true, 1000), 'settled')
  assert.equal(reissueDecision(job({ cancelled: true }), true, 1000), 'settled')
})
