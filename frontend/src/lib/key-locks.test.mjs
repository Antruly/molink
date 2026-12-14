import assert from 'node:assert/strict'
import test from 'node:test'
import { locksChanged, readKeyboardLocks } from './key-locks.ts'

const fake = (caps, num) => ({
  isTrusted: true,
  getModifierState: (key) =>
    key === 'CapsLock' ? caps : key === 'NumLock' ? num : false,
})

test('the viewer reports both lock keys from its own keyboard', () => {
  assert.deepEqual(readKeyboardLocks(fake(true, false)), {
    caps: true,
    num: false,
  })
  assert.deepEqual(readKeyboardLocks(fake(false, true)), {
    caps: false,
    num: true,
  })
})

test('a browser without getModifierState reports no state instead of all-off', () => {
  assert.equal(readKeyboardLocks(undefined), null)
  assert.equal(readKeyboardLocks(null), null)
  assert.equal(readKeyboardLocks({}), null)
})

test('a key the page built itself never claims a lock state', () => {
  // `new KeyboardEvent()` with no `modifierCapsLock` answers false for both
  // locks, and the Android key strip sends its keys this way. Reporting that
  // as "viewer has both locks off" clears the host's locks on the first press.
  const synthetic = { ...fake(false, false), isTrusted: false }
  assert.equal(readKeyboardLocks(synthetic), null)
  const syntheticCaps = { ...fake(true, false), isTrusted: false }
  assert.equal(readKeyboardLocks(syntheticCaps), null)
})

test('an event without isTrusted is treated as a real key', () => {
  const oldBrowser = {
    getModifierState: (key) => key === 'CapsLock',
  }
  assert.deepEqual(readKeyboardLocks(oldBrowser), { caps: true, num: false })
})

test('a throwing getModifierState does not break key forwarding', () => {
  const broken = {
    getModifierState: () => {
      throw new Error('unsupported')
    },
  }
  assert.equal(readKeyboardLocks(broken), null)
})

test('the first key always carries the state, later keys only on a change', () => {
  const off = { caps: false, num: false }
  const capsOn = { caps: true, num: false }
  assert.equal(locksChanged(null, off), true)
  assert.equal(locksChanged(off, { ...off }), false)
  assert.equal(locksChanged(off, capsOn), true)
  assert.equal(locksChanged(capsOn, off), true)
  assert.equal(locksChanged(off, null), false)
})
