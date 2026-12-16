import test from 'node:test'
import assert from 'node:assert/strict'

import { sessionTransport } from './transport-stats.ts'

test('sessionTransport reads a QUIC session as quic, not fallback', () => {
  assert.deepEqual(
    sessionTransport({
      label: 'quic',
      protocol: 'quic',
      path: 'direct',
      carrier: 'quic',
    }),
    { label: 'quic', quic: true, reason: '', path: 'direct' },
  )
})

test('sessionTransport keeps the label and reason of a fallback', () => {
  assert.deepEqual(
    sessionTransport({
      label: 'ws',
      protocol: 'websocket',
      path: 'direct',
      carrier: 'fallback',
      reason: 'peer-not-quic',
    }),
    { label: 'ws', quic: false, reason: 'peer-not-quic', path: 'direct' },
  )
  assert.deepEqual(
    sessionTransport({
      label: 'quic-relay',
      protocol: 'quic',
      path: 'relay',
      carrier: 'quic',
      reason: '',
    }),
    { label: 'quic-relay', quic: true, reason: '', path: 'relay' },
  )
})

test('sessionTransport treats an unmarked carrier as fallback', () => {
  assert.deepEqual(sessionTransport({ label: 'ws-relay', path: 'relay' }), {
    label: 'ws-relay',
    quic: false,
    reason: '',
    path: 'relay',
  })
})

test('sessionTransport hides a missing or empty block', () => {
  assert.equal(sessionTransport(undefined), null)
  assert.equal(sessionTransport(null), null)
  assert.equal(sessionTransport({}), null)
  assert.equal(sessionTransport({ label: '  ' }), null)
})

test('sessionTransport falls back to the protocol name', () => {
  assert.deepEqual(sessionTransport({ protocol: 'http3', carrier: 'quic' }), {
    label: 'http3',
    quic: true,
    reason: '',
    path: '',
  })
})
