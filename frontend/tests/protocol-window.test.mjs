import assert from 'node:assert/strict'
import test from 'node:test'
import { readProtocolWindow } from '../src/lib/protocol-window.ts'

test('a host from before the window existed stays compatible', () => {
  const verdict = readProtocolWindow({ type: 'hello_required' }, 1)
  assert.equal(verdict.stated, false)
  assert.equal(verdict.compatible, true)
})

test('the current single-version window accepts the page', () => {
  const verdict = readProtocolWindow(
    { type: 'hello_required', protocol_min: 1, protocol_max: 1 },
    1,
  )
  assert.equal(verdict.stated, true)
  assert.equal(verdict.min, 1)
  assert.equal(verdict.max, 1)
  assert.equal(verdict.compatible, true)
})

test('a host that retired this page version is refused', () => {
  const verdict = readProtocolWindow(
    { protocol_min: 2, protocol_max: 3 },
    1,
  )
  assert.equal(verdict.compatible, false)
})

test('a host older than the page is refused', () => {
  const verdict = readProtocolWindow({ protocol_max: 0, protocol_min: 0 }, 1)
  // Zero is not a usable version; both bounds are ignored.
  assert.equal(verdict.compatible, true)

  const real = readProtocolWindow({ protocol_max: 0.5 }, 1)
  assert.equal(real.stated, true)
  assert.equal(real.compatible, false)
})

test('one stated bound is enough to refuse', () => {
  const tooNew = readProtocolWindow({ protocol_min: 2 }, 1)
  assert.equal(tooNew.compatible, false)
  const okay = readProtocolWindow({ protocol_min: 1 }, 1)
  assert.equal(okay.compatible, true)
})

test('unreadable fields are ignored like any other unknown field', () => {
  for (const value of ['2', null, undefined, true, Number.NaN, Infinity, -1]) {
    const verdict = readProtocolWindow(
      { protocol_min: value, protocol_max: value },
      1,
    )
    assert.equal(verdict.stated, false, String(value))
    assert.equal(verdict.compatible, true, String(value))
  }
})

test('an inverted window is treated as no statement', () => {
  const verdict = readProtocolWindow(
    { protocol_min: 3, protocol_max: 1 },
    1,
  )
  assert.equal(verdict.stated, false)
  assert.equal(verdict.compatible, true)
})
