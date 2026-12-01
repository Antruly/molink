import assert from 'node:assert/strict'
import test from 'node:test'

import { isSameOriginTarget } from '../src/lib/same-origin.ts'

test('a phone page connecting to its own host is same-origin', () => {
  assert.equal(isSameOriginTarget('192.168.1.50', '28418', '192.168.1.50', 28418), true)
})

test('the emulator alias to the host page is same-origin', () => {
  assert.equal(isSameOriginTarget('10.0.2.2', '28018', '10.0.2.2', 28018), true)
})

test('a public address without hairpin still matches itself', () => {
  assert.equal(isSameOriginTarget('molink.ssvr.top', '28418', 'molink.ssvr.top', 28418), true)
})

test('a different port is not same-origin', () => {
  assert.equal(isSameOriginTarget('192.168.1.50', '28418', '192.168.1.50', 28419), false)
})

test('a different host is not same-origin', () => {
  assert.equal(isSameOriginTarget('192.168.1.50', '28418', '192.168.1.51', 28418), false)
})

test('a page with no origin (native shell) never matches', () => {
  assert.equal(isSameOriginTarget('', '', '192.168.1.50', 28418), false)
})

test('IPv6 brackets on either side still match', () => {
  assert.equal(isSameOriginTarget('[::1]', '28418', '::1', 28418), true)
  assert.equal(isSameOriginTarget('::1', '28418', '[::1]', 28418), true)
})

test('default ports match an empty location.port', () => {
  assert.equal(isSameOriginTarget('host.example', '', 'host.example', 80), true)
  assert.equal(isSameOriginTarget('host.example', '', 'host.example', 443), true)
  assert.equal(isSameOriginTarget('host.example', '', 'host.example', 28418), false)
})

test('case differences do not break the match', () => {
  assert.equal(isSameOriginTarget('Host.Example', '28418', 'host.example', 28418), true)
})
