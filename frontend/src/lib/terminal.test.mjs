// Unit tests for the terminal wire format.
//
// The session channel (packet type 0x1a) reuses the `/ws/terminal` bodies, so
// both paths must agree byte for byte. The output fixture below was produced by
// the host's own encoder (`protocol::encode_terminal_output` in
// backend/src/protocol/terminal_frame.h) rather than by this module, so a
// change on either side that breaks compatibility fails here.
//
// Run with: npm test  (Node's built-in runner strips the TypeScript types).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  TERM_FRAME_INPUT,
  TERM_FRAME_OUTPUT,
  applyOutputFrame,
  decodeTerminalBody,
  encodeTerminalInputBody,
  isTerminalMessageType,
} from './terminal.ts'
import { PACKET_HEADER_BYTES, PacketType, encodePacket } from './protocol.ts'

function hex(text) {
  return Uint8Array.from(text.match(/../g).map((pair) => parseInt(pair, 16)))
}

/// `encode_terminal_output(7, 4096, "hi\r\n", 4)` from the host.
const HOST_OUTPUT = '010700000000000000001000000000000068690d0a'
/// `encode_terminal_input(7, "ls\n", 3)` from the host.
const HOST_INPUT = '0207000000000000006c730a'

test('decodes a host-built output body', () => {
  const body = decodeTerminalBody(hex(HOST_OUTPUT))
  assert.notEqual(body, null)
  assert.equal(body.kind, TERM_FRAME_OUTPUT)
  assert.equal(body.id, 7)
  assert.equal(body.seq, 4096)
  assert.equal(new TextDecoder().decode(body.data), 'hi\r\n')
})

test('decodes a host-built input body', () => {
  const body = decodeTerminalBody(hex(HOST_INPUT))
  assert.notEqual(body, null)
  assert.equal(body.kind, TERM_FRAME_INPUT)
  assert.equal(body.id, 7)
  assert.equal(body.seq, 0)
  assert.equal(new TextDecoder().decode(body.data), 'ls\n')
})

test('input bodies round trip through this module', () => {
  const data = new TextEncoder().encode('echo hi\n')
  const body = decodeTerminalBody(encodeTerminalInputBody(42, data))
  assert.notEqual(body, null)
  assert.equal(body.kind, TERM_FRAME_INPUT)
  assert.equal(body.id, 42)
  assert.equal(new TextDecoder().decode(body.data), 'echo hi\n')
})

test('an empty payload is a valid input frame', () => {
  const body = decodeTerminalBody(encodeTerminalInputBody(1, new Uint8Array(0)))
  assert.notEqual(body, null)
  assert.equal(body.data.length, 0)
})

test('rejects the frames the host rejects', () => {
  // Empty body.
  assert.equal(decodeTerminalBody(new Uint8Array(0)), null)
  // Unknown kind.
  assert.equal(decodeTerminalBody(Uint8Array.from([9, 0, 0])), null)
  // Output body one byte short of its 17-byte header (16 bytes, no payload).
  assert.equal(decodeTerminalBody(hex('010700000000000000001000000000000')), null)
  // Input body shorter than its 9-byte header.
  assert.equal(decodeTerminalBody(hex('02070000000000')), null)
  // Terminal id 0: the host numbers terminals from 1, so this is a
  // truncated or hand-built frame.
  assert.equal(
    decodeTerminalBody(encodeTerminalInputBody(0, new TextEncoder().encode('x'))),
    null,
  )
})

test('an input body carries no sequence number', () => {
  const body = decodeTerminalBody(hex(HOST_INPUT))
  assert.equal(body.seq, 0)
})

test('terminal bodies ride a MOLK packet with type 0x1a', () => {
  const data = new TextEncoder().encode('pwd\n')
  const payload = encodeTerminalInputBody(3, data)
  const packet = encodePacket({
    version: 1,
    type: PacketType.terminalData,
    flags: 0,
    session: 0,
    seq: 0,
    tsUs: 0,
    payload,
  })
  assert.equal(packet[5], 0x1a)
  assert.equal(packet.length, PACKET_HEADER_BYTES + payload.length)
  const decoded = decodeTerminalBody(packet.subarray(PACKET_HEADER_BYTES))
  assert.equal(decoded.id, 3)
  assert.equal(new TextDecoder().decode(decoded.data), 'pwd\n')
})

test('only term-* control types belong to the terminal channel', () => {
  for (const type of [
    'term-open',
    'term-opened',
    'term-attach',
    'term-attached',
    'term-resize',
    'term-close',
    'term-exit',
  ]) {
    assert.equal(isTerminalMessageType(type), true, type)
  }
  for (const type of ['welcome', 'error', 'clipboard-sync', 'chat', undefined, 7]) {
    assert.equal(isTerminalMessageType(type), false, String(type))
  }
})

test('a replay overlap is trimmed against the rendered counter', () => {
  // The host replays from the last rendered byte; the live stream may race it.
  const replayed = { seq: 10, data: new TextEncoder().encode('0123456789') }
  const live = { seq: 15, data: new TextEncoder().encode('56789X') }
  // Bytes 10..19: nothing new once 25 bytes are rendered.
  assert.equal(applyOutputFrame(25, replayed), null)
  // Bytes 17..19 of that replay are still unseen.
  const overlap = applyOutputFrame(17, replayed)
  assert.equal(overlap.seq, 20)
  assert.equal(new TextDecoder().decode(overlap.data), '789')
  // A live frame that starts before the counter only contributes its tail.
  const tail = applyOutputFrame(17, live)
  assert.equal(tail.seq, 21)
  assert.equal(new TextDecoder().decode(tail.data), '789X')
})
