// The Wayland notice: which advice a host needs depends on whether the portal
// granted capture and input, and a dismissal persists so it never comes back.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  WAYLAND_NOTICE_DISMISS_KEY,
  dismissWaylandNotice,
  normalizeSessionType,
  shouldShowWaylandNotice,
  waylandNoticeDismissed,
  waylandNoticeKind,
} from './session-type.ts'

function fakeStorage(initial = {}) {
  const items = new Map(Object.entries(initial))
  return {
    getItem(key) {
      return items.has(key) ? items.get(key) : null
    },
    setItem(key, value) {
      items.set(key, String(value))
    },
    dump() {
      return Object.fromEntries(items)
    },
  }
}

test('only x11 and wayland are real session types', () => {
  assert.equal(normalizeSessionType('wayland'), 'wayland')
  assert.equal(normalizeSessionType('x11'), 'x11')
  assert.equal(normalizeSessionType(undefined), 'unknown')
  assert.equal(normalizeSessionType(null), 'unknown')
  assert.equal(normalizeSessionType(''), 'unknown')
  assert.equal(normalizeSessionType('WAYLAND'), 'unknown')
})

test('a fully granted portal needs no notice', () => {
  assert.equal(
    waylandNoticeKind('wayland', 'wayland-portal', 'wayland-portal'),
    null,
  )
  assert.equal(waylandNoticeKind('x11', 'x11-shm', 'xtest'), null)
  assert.equal(waylandNoticeKind('unknown', 'x11-shm', 'xtest'), null)
})

test('an XWayland fallback explains that nothing was granted', () => {
  for (const capture of ['x11-shm', 'x11', 'synthetic', undefined, '']) {
    assert.equal(
      waylandNoticeKind('wayland', capture, 'xtest'),
      'fallback',
      `capture=${String(capture)}`,
    )
  }
  // An older core reports no backends at all; that is the fallback too.
  assert.equal(waylandNoticeKind('wayland', undefined, undefined), 'fallback')
})

test('portal capture without remote control gets the input-only advice', () => {
  assert.equal(
    waylandNoticeKind('wayland', 'wayland-portal', 'xtest'),
    'input-only',
  )
  assert.equal(
    waylandNoticeKind('wayland', 'wayland-portal', undefined),
    'input-only',
  )
})

test('the notice shows for a real kind and only then', () => {
  assert.equal(shouldShowWaylandNotice('fallback', false), true)
  assert.equal(shouldShowWaylandNotice('input-only', false), true)
  assert.equal(shouldShowWaylandNotice(null, false), false)
  // Blocked storage reads as "not dismissed" and keeps the warning visible.
  assert.equal(shouldShowWaylandNotice('fallback', false), true)
})

test('a dismissal persists and hides the notice from then on', () => {
  const storage = fakeStorage()
  assert.equal(waylandNoticeDismissed(storage), false)
  assert.equal(
    shouldShowWaylandNotice('fallback', waylandNoticeDismissed(storage)),
    true,
  )

  dismissWaylandNotice(storage)
  assert.equal(storage.dump()[WAYLAND_NOTICE_DISMISS_KEY], '1')
  assert.equal(waylandNoticeDismissed(storage), true)
  assert.equal(
    shouldShowWaylandNotice('fallback', waylandNoticeDismissed(storage)),
    false,
  )

  // A fresh read of the same storage (next launch) stays dismissed.
  assert.equal(
    shouldShowWaylandNotice('input-only', waylandNoticeDismissed(storage)),
    false,
  )
})

test('storage failures never break the UI', () => {
  const broken = {
    getItem() {
      throw new Error('blocked')
    },
    setItem() {
      throw new Error('blocked')
    },
  }
  assert.equal(waylandNoticeDismissed(broken), false)
  assert.doesNotThrow(() => dismissWaylandNotice(broken))
  assert.equal(waylandNoticeDismissed(null), false)
  assert.doesNotThrow(() => dismissWaylandNotice(null))
})
