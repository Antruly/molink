// Unit tests for the connection QR payload the desktop renders and the phone
// scans. The Kotlin side (net/ScanPayloadTest.kt) reads the same shape back;
// these cases pin the text that goes into the picture.
import test from 'node:test'
import assert from 'node:assert/strict'

import { scanPayload } from './scan-code.ts'

const id = 'HAE-SUP-XRM'

test('a full code carries the id, the LAN address and the port', () => {
  assert.equal(
    scanPayload({ id, host: '192.168.2.112', port: 28418, name: 'DESKTOP-A' }),
    'molink://connect?id=HAESUPXRM&host=192.168.2.112&port=28418&name=DESKTOP-A',
  )
})

test('the id is compact: dashes and lowercase are normalised', () => {
  assert.equal(
    scanPayload({ id: 'hae-sup-xrm', host: '10.0.0.5', port: 28418 }),
    'molink://connect?id=HAESUPXRM&host=10.0.0.5&port=28418',
  )
})

test('a host without a directory registration still yields a code', () => {
  // A machine that never registered has no id; the LAN address is enough.
  assert.equal(
    scanPayload({ id: '', host: '10.0.0.5', port: 28418 }),
    'molink://connect?host=10.0.0.5&port=28418',
  )
})

test('a malformed id is left out instead of being sent as half an id', () => {
  assert.equal(scanPayload({ id: 'ABC', host: '10.0.0.5', port: 28418 }), 'molink://connect?host=10.0.0.5&port=28418')
})

test('a non-ASCII name is percent encoded', () => {
  assert.equal(
    scanPayload({ id, host: '10.0.0.5', port: 28418, name: '办公室' }),
    'molink://connect?id=HAESUPXRM&host=10.0.0.5&port=28418&name=%E5%8A%9E%E5%85%AC%E5%AE%A4',
  )
})

test('an address with a dot is not mistaken for an id', () => {
  const text = scanPayload({ id: 'DESKTOP-A', host: '192.168.2.112', port: 28418 })
  assert.equal(text, 'molink://connect?host=192.168.2.112&port=28418')
})
