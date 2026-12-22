// Which Telegram events `/api/stats.telegram` says are subscribed.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  telegramApprovalCounts,
  telegramBindPhase,
  telegramEventDelivery,
  telegramEvents,
  telegramEventLabelKey,
} from './telegram-stats.ts'

test('no block or no subscriptions yields an empty list', () => {
  assert.deepEqual(telegramEvents(undefined), [])
  assert.deepEqual(telegramEvents(null), [])
  assert.deepEqual(telegramEvents({}), [])
})

test('events come back in the start-up line order', () => {
  assert.deepEqual(
    telegramEvents({
      access_requests: true,
      session_events: true,
      alerts: true,
    }),
    ['access_request', 'session_event', 'alert'],
  )
  assert.deepEqual(telegramEvents({ alerts: true }), ['alert'])
})

test('an old core that omits alerts is not credited with it', () => {
  assert.deepEqual(
    telegramEvents({ access_requests: true, session_events: true }),
    ['access_request', 'session_event'],
  )
})

test('non-true values do not count as subscribed', () => {
  assert.deepEqual(
    telegramEvents({
      access_requests: 1,
      alerts: undefined,
    }),
    [],
  )
})

test('each event has a stable label key', () => {
  assert.equal(telegramEventLabelKey('access_request'), 'stats.telegramEventAccess')
  assert.equal(telegramEventLabelKey('session_event'), 'stats.telegramEventSession')
  assert.equal(telegramEventLabelKey('alert'), 'stats.telegramEventAlert')
})

test('bind phase separates bound, waiting for the bind code, and old cores', () => {
  assert.equal(telegramBindPhase({ bound: true, binding: false }), 'bound')
  assert.equal(telegramBindPhase({ bound: false, binding: true }), 'binding')
  assert.equal(telegramBindPhase({ bound: false, binding: false }), 'unknown')
  assert.equal(telegramBindPhase({}), 'unknown')
  assert.equal(telegramBindPhase(null), 'unknown')
  assert.equal(telegramBindPhase(undefined), 'unknown')
})

test('bound wins over a stale binding flag', () => {
  assert.equal(telegramBindPhase({ bound: true, binding: true }), 'bound')
})

test('event delivery is absent when an old core omits all three counters', () => {
  assert.equal(telegramEventDelivery(undefined), null)
  assert.equal(telegramEventDelivery({}), null)
  assert.deepEqual(telegramEventDelivery({ events_sent: 2 }), {
    sent: 2,
    failed: 0,
    dropped: 0,
  })
})

test('event delivery reports sent, failed and dropped counts', () => {
  assert.deepEqual(
    telegramEventDelivery({
      events_sent: 7,
      events_failed: 1,
      events_dropped: 3,
    }),
    { sent: 7, failed: 1, dropped: 3 },
  )
})

test('event delivery coerces missing or invalid counters to zero', () => {
  assert.deepEqual(
    telegramEventDelivery({
      events_failed: -4,
      events_dropped: Number.NaN,
    }),
    { sent: 0, failed: 0, dropped: 0 },
  )
})

test('approval counters are absent when an old core omits all five fields', () => {
  assert.equal(telegramApprovalCounts(undefined), null)
  assert.equal(telegramApprovalCounts(null), null)
  assert.equal(telegramApprovalCounts({}), null)
  assert.equal(telegramApprovalCounts({ sent: 3, failed: 1 }), null)
})

test('approval counters report commands, outcomes and stale buttons', () => {
  assert.deepEqual(
    telegramApprovalCounts({
      commands: 4,
      approved: 2,
      denied: 1,
      ignored: 3,
      callbacks_stale: 5,
    }),
    { commands: 4, approved: 2, denied: 1, ignored: 3, stale: 5 },
  )
})

test('approval counters coerce missing or invalid values to zero', () => {
  assert.deepEqual(telegramApprovalCounts({ commands: 1 }), {
    commands: 1,
    approved: 0,
    denied: 0,
    ignored: 0,
    stale: 0,
  })
  assert.deepEqual(
    telegramApprovalCounts({
      approved: -2,
      denied: Number.NaN,
      ignored: 2.9,
      callbacks_stale: 0,
    }),
    { commands: 0, approved: 0, denied: 0, ignored: 2, stale: 0 },
  )
})
