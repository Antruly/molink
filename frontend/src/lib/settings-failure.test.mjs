// A failed settings save has to name the control that was refused: the
// allowlist is a free-text field, and "save failed" leaves the user guessing
// which of several CIDRs is wrong. The core reports the 1-based token index.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  settingsFailureFrom,
  settingsFailureNoteKey,
} from './settings-failure.ts'

test('settingsFailureFrom keeps the code and the entry index', () => {
  assert.deepEqual(
    settingsFailureFrom({ code: 'invalid_ip_allowlist', entry: 3 }),
    { code: 'invalid_ip_allowlist', entry: 3 },
  )
})

test('settingsFailureFrom treats a missing or bogus entry as 0', () => {
  assert.deepEqual(settingsFailureFrom({ code: 'invalid_ip_allowlist' }), {
    code: 'invalid_ip_allowlist',
    entry: 0,
  })
  for (const bad of [0, -1, 2.5, '3', null, undefined, Number.NaN]) {
    assert.deepEqual(
      settingsFailureFrom({ code: 'invalid_ip_allowlist', entry: bad }),
      { code: 'invalid_ip_allowlist', entry: 0 },
      `entry=${String(bad)}`,
    )
  }
})

test('settingsFailureFrom ignores anything without a stable code', () => {
  for (const value of [null, undefined, 'settings_failed', 42, {}, { code: '' }, { code: 7 }]) {
    assert.equal(settingsFailureFrom(value), null, JSON.stringify(value))
  }
})

test('settingsFailureNoteKey explains only the allowlist', () => {
  assert.equal(
    settingsFailureNoteKey({ code: 'invalid_ip_allowlist', entry: 2 }),
    'settings.ipAllowlistInvalid',
  )
  assert.equal(settingsFailureNoteKey({ code: 'loopback_only', entry: 0 }), null)
  assert.equal(settingsFailureNoteKey(null), null)
})
