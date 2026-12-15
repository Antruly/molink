// Relative pointer input: what a pointer-locked page sends instead of a
// position.
//
// Run with: npm test  (Node's built-in test runner strips the TypeScript
// types of the imported module without a build step.)
import test from 'node:test'
import assert from 'node:assert/strict'

import { RelativeInputQueue } from './pointer-rel.ts'

/// A clock the test drives by hand, so "one event per frame" is a statement
/// about the code, not about how fast the test machine is.
function manualClock() {
  let next = 1
  const pending = new Map()
  const clock = {
    request(callback) {
      const handle = next++
      pending.set(handle, callback)
      return handle
    },
    cancel(handle) {
      pending.delete(handle)
    },
  }
  return {
    clock,
    frames() {
      return pending.size
    },
    frame() {
      const callbacks = [...pending.values()]
      pending.clear()
      for (const callback of callbacks) callback()
    },
  }
}

test('moves in one frame are summed into one event', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(0.001, 0)
  queue.move(0.002, -0.003)
  queue.move(0, 0.001)
  assert.equal(sent.length, 0, 'nothing goes out before the frame')
  drive.frame()
  assert.deepEqual(sent, [{ k: 'rel', dx: 0.003, dy: -0.002 }])
})

test('a second frame is a second event, not a new queue', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(0.01, 0)
  drive.frame()
  queue.move(0, 0.01)
  drive.frame()
  assert.deepEqual(sent, [
    { k: 'rel', dx: 0.01, dy: 0 },
    { k: 'rel', dx: 0, dy: 0.01 },
  ])
})

test('a frame that cancels out sends nothing', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(0.004, 0.004)
  queue.move(-0.004, -0.004)
  drive.frame()
  assert.equal(sent.length, 0)
})

test('one pixel on a 4K picture stays visible after rounding', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  // 1 px of a 3840-wide picture: the smallest step a real pointer makes.
  queue.move(1 / 3840, 0)
  drive.frame()
  assert.equal(sent.length, 1)
  assert.equal(sent[0].dx, 0.00026)
  assert.equal(sent[0].dy, 0)
})

test('a tiny sub-resolution step waits for more instead of vanishing', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  // 0.000002 of the width is below the wire resolution (and so is the 0.000004
  // the two frames add up to), so neither may be rounded away and forgotten:
  // a slow drag at 60 fps would otherwise never move the remote pointer.
  queue.move(0.000002, 0)
  drive.frame()
  queue.move(0.000002, 0)
  drive.frame()
  assert.equal(sent.length, 0)
  queue.move(0.0002, 0)
  drive.frame()
  assert.equal(sent.length, 1)
  assert.equal(sent[0].dx, 0.0002)
})

test('non-finite input is ignored rather than sent as NaN', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(Number.NaN, 0.01)
  queue.move(Number.POSITIVE_INFINITY, 0)
  drive.frame()
  assert.equal(sent.length, 0)
})

test('flush sends the pending motion now', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(0.02, 0.03)
  queue.flush()
  assert.deepEqual(sent, [{ k: 'rel', dx: 0.02, dy: 0.03 }])
  assert.equal(drive.frames(), 0, 'the scheduled frame was cancelled')
})

test('a closed queue drops moves and its pending frame', () => {
  const sent = []
  const drive = manualClock()
  const queue = new RelativeInputQueue((events) => sent.push(...events), drive.clock)

  queue.move(0.01, 0)
  queue.close()
  assert.equal(queue.isClosed, true)
  queue.move(0.02, 0)
  drive.frame()
  assert.equal(sent.length, 0)
})
