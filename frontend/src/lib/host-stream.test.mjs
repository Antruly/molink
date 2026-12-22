// The session line's per-viewer stream label: codec names, the bitrate
// formatting shared with the host-wide metrics, and the cases where a core or
// a viewer has nothing to report yet.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  formatKbps,
  inputAgo,
  memorySize,
  streamCodecLabel,
  streamSummary,
  trafficSize,
  uptimeSpan,
  viewerStale,
} from './host-stream.ts'

test('the host codec bytes map to the names people know', () => {
  assert.equal(streamCodecLabel('h264'), 'H.264')
  assert.equal(streamCodecLabel('vp9'), 'VP9')
  assert.equal(streamCodecLabel('vp8'), 'VP8')
  assert.equal(streamCodecLabel('av1'), 'AV1')
})

test('an unknown or missing codec renders as nothing', () => {
  assert.equal(streamCodecLabel('none'), '')
  assert.equal(streamCodecLabel(undefined), '')
  assert.equal(streamCodecLabel(''), '')
})

test('kbps stays kbps until a megabit, then reads in Mbps', () => {
  assert.equal(formatKbps(850), '850 kbps')
  assert.equal(formatKbps(999), '999 kbps')
  assert.equal(formatKbps(1000), '1.0 Mbps')
  assert.equal(formatKbps(8250), '8.3 Mbps')
})

test('a rate that is zero or missing is a dash, not 0 kbps', () => {
  assert.equal(formatKbps(0), '—')
  assert.equal(formatKbps(-1), '—')
  assert.equal(formatKbps(Number.NaN), '—')
})

test('the summary drops the rate while the first window is open', () => {
  assert.equal(streamSummary('h264', undefined), 'H.264')
  assert.equal(streamSummary('h264', 0), 'H.264')
  assert.equal(streamSummary('vp9', 8250), 'VP9 · 8.3 Mbps')
})

test('a session without a stream reports nothing at all', () => {
  assert.equal(streamSummary('none', 1200), '')
  assert.equal(streamSummary(undefined, undefined), '')
})

test('time since an input event keeps ms, then s, then min', () => {
  assert.equal(inputAgo(0), '0 ms')
  assert.equal(inputAgo(-5), '0 ms')
  assert.equal(inputAgo(Number.NaN), '0 ms')
  assert.equal(inputAgo(420), '420 ms')
  assert.equal(inputAgo(999), '999 ms')
  assert.equal(inputAgo(1500), '1.5 s')
  assert.equal(inputAgo(59900), '59.9 s')
  assert.equal(inputAgo(120000), '2 min')
})

test('host memory rounds to MiB, then one decimal in GiB', () => {
  assert.equal(memorySize(64 * 1024 * 1024), '64 MiB')
  assert.equal(memorySize(1.5 * 1024 * 1024 * 1024), '1.5 GiB')
  assert.equal(memorySize(1024 * 1024 * 1024), '1.0 GiB')
})

test('memory the platform could not report is a dash, not 0 MiB', () => {
  assert.equal(memorySize(0), '—')
  assert.equal(memorySize(-1), '—')
  assert.equal(memorySize(Number.NaN), '—')
})

test('host uptime drops the finer unit as the span grows', () => {
  assert.equal(uptimeSpan(0), '0s')
  assert.equal(uptimeSpan(45000), '45s')
  assert.equal(uptimeSpan(61000), '1m 1s')
  assert.equal(uptimeSpan(3661000), '1h 1m')
  assert.equal(uptimeSpan(90061000), '1d 1h')
})

test('uptime the host could not report reads as zero, not negative', () => {
  assert.equal(uptimeSpan(-5), '0s')
  assert.equal(uptimeSpan(Number.NaN), '0s')
})

test('a viewer that has been silent for over six seconds reads stale', () => {
  assert.equal(viewerStale(6001), true)
  assert.equal(viewerStale(9000), true)
})

test('a fresh or unreported viewer age is not stale', () => {
  assert.equal(viewerStale(0), false)
  assert.equal(viewerStale(6000), false)
  assert.equal(viewerStale(350), false)
  assert.equal(viewerStale(undefined), false)
  assert.equal(viewerStale(Number.NaN), false)
})

test('session traffic stays in KiB until a mebibyte, then reads in MiB', () => {
  assert.equal(trafficSize(0), '—')
  assert.equal(trafficSize(-5), '—')
  assert.equal(trafficSize(768), '768 B')
  assert.equal(trafficSize(19200), '19 KiB')
  assert.equal(trafficSize(1024 * 1024), '1 MiB')
  assert.equal(trafficSize(3 * 1024 * 1024), '3 MiB')
  assert.equal(trafficSize(2.5 * 1024 * 1024 * 1024), '2.5 GiB')
})
