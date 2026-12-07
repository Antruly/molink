// Host literals as they reach a URL authority and as the page decides whether
// a target is this same machine. The core binds `::` by default (dual-stack),
// so the wildcard must never be treated as a dialable address, and `[::1]`
// from window.location.hostname must compare equal to a typed `::1`.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  formatHost,
  isAnyAddressHost,
  isLoopbackHost,
  normalizeHost,
} from './net.ts'

test('formatHost brackets IPv6 literals once', () => {
  assert.equal(formatHost('127.0.0.1'), '127.0.0.1')
  assert.equal(formatHost('example.com'), 'example.com')
  assert.equal(formatHost('::1'), '[::1]')
  assert.equal(formatHost('[::1]'), '[::1]')
  assert.equal(formatHost('  ::1  '), '[::1]')
  assert.equal(formatHost('240e:370:503:1831::1'), '[240e:370:503:1831::1]')
})

test('normalizeHost drops brackets and case', () => {
  assert.equal(normalizeHost('[::1]'), '::1')
  assert.equal(normalizeHost('[240E:370::1]'), '240e:370::1')
  assert.equal(normalizeHost(' LocalHost '), 'localhost')
  assert.equal(normalizeHost('127.0.0.1'), '127.0.0.1')
})

test('the wildcard is never a dialable address', () => {
  for (const host of ['', '0.0.0.0', '::', '[::]', ' [::] ']) {
    assert.equal(isAnyAddressHost(host), true, host)
  }
  for (const host of ['127.0.0.1', '::1', '[::1]', '192.168.2.112', 'molink.lan']) {
    assert.equal(isAnyAddressHost(host), false, host)
  }
})

test('loopback covers IPv4, IPv6 and the wildcard', () => {
  for (const host of ['127.0.0.1', '127.1.2.3', 'localhost', '::1', '[::1]',
                      '0.0.0.0', '::']) {
    assert.equal(isLoopbackHost(host), true, host)
  }
  for (const host of ['192.168.2.112', '240e:370:503:1831::1', 'example.com']) {
    assert.equal(isLoopbackHost(host), false, host)
  }
})
