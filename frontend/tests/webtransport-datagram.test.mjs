import test from 'node:test'
import assert from 'node:assert/strict'

import { DatagramAssembler } from '../src/lib/wt-datagram.ts'

/// Builds one datagram the way the host's fragment_frame() does: channel
/// byte, frame id (u32 LE), index (u16 LE), count (u16 LE), payload.
function fragment(channel, frameId, index, count, payload) {
  const out = new Uint8Array(9 + payload.length)
  out[0] = channel
  const view = new DataView(out.buffer)
  view.setUint32(1, frameId, true)
  view.setUint16(5, index, true)
  view.setUint16(7, count, true)
  out.set(payload, 9)
  return out
}

test('reassembles a video frame from 9-byte-header datagrams', () => {
  const a = new DatagramAssembler()
  const first = new Uint8Array([1, 2, 3, 4])
  const second = new Uint8Array([5, 6, 7])
  assert.equal(a.push(fragment(0, 7, 0, 2, first)), null)
  const frame = a.push(fragment(0, 7, 1, 2, second))
  assert.ok(frame !== null)
  assert.deepEqual([...frame], [1, 2, 3, 4, 5, 6, 7])
})

test('handles out-of-order fragments and drops a superseded frame', () => {
  const a = new DatagramAssembler()
  assert.equal(a.push(fragment(0, 9, 1, 2, new Uint8Array([3, 4]))), null)
  // Newer frame id abandons the partial one.
  assert.equal(a.push(fragment(0, 10, 0, 2, new Uint8Array([8]))), null)
  assert.equal(a.push(fragment(0, 10, 1, 2, new Uint8Array([9]))).length, 2)
  assert.deepEqual([...a.push(fragment(0, 11, 1, 2, new Uint8Array([4]))) ?? []], [])
  const done = a.push(fragment(0, 11, 0, 2, new Uint8Array([3])))
  assert.deepEqual([...done], [3, 4])
})

test('keeps audio and video assemblers independent', () => {
  const video = new DatagramAssembler()
  const audio = new DatagramAssembler()
  assert.equal(video.push(fragment(0, 1, 0, 2, new Uint8Array([1]))), null)
  // An audio datagram interleaved must not reset the video frame.
  assert.equal(audio.push(fragment(1, 2, 0, 2, new Uint8Array([9]))), null)
  const videoFrame = video.push(fragment(0, 1, 1, 2, new Uint8Array([2])))
  assert.deepEqual([...videoFrame], [1, 2])
  const audioFrame = audio.push(fragment(1, 2, 1, 2, new Uint8Array([8])))
  assert.deepEqual([...audioFrame], [9, 8])
})
