// Pointer input coalescing: a fast drag must not turn every raw pointermove
// into its own message. These tests drive the queue with an explicit frame
// clock, so "one frame" is neither wall time nor a real animation frame.
import test from 'node:test'
import assert from 'node:assert/strict'

import { PointerInputQueue } from '../src/lib/pointer-batch.ts'

/// A frame clock whose callbacks run only when the test says so.
class ManualClock {
  constructor() {
    this.next = 1
    this.tasks = new Map()
  }

  request(callback) {
    const handle = this.next
    this.next += 1
    this.tasks.set(handle, callback)
    return handle
  }

  cancel(handle) {
    this.tasks.delete(handle)
  }

  frame() {
    const tasks = [...this.tasks.values()]
    this.tasks.clear()
    for (const task of tasks) task()
  }

  get pending() {
    return this.tasks.size
  }
}

function recorder() {
  const messages = []
  const clock = new ManualClock()
  const queue = new PointerInputQueue(
    (events) => messages.push(events),
    clock,
  )
  const events = () => messages.flat()
  return { queue, clock, messages, events }
}

test('200 moves coalesce to one move per frame and the last position wins', () => {
  const sent = []
  const clock = new ManualClock()
  const queue = new PointerInputQueue((events) => sent.push(events), clock)

  const point = (i) => ({ x: i / 199, y: 1 - i / 199 })
  queue.press(point(0), 1)
  let frames = 0
  for (let i = 1; i <= 200; i += 1) {
    queue.move(point(i))
    if (i % 4 === 0) {
      clock.frame()
      frames += 1
    }
  }
  clock.frame() // the tail of the last group
  frames += 1

  const moves = sent.flat().filter((event) => event.k === 'move')
  // The press position plus at most one move per frame; 200 raw events never
  // become 200 messages.
  assert.ok(
    moves.length <= frames,
    `${moves.length} moves for ${frames} frames`,
  )
  assert.deepEqual(moves.at(-1), { k: 'move', ...point(200) })
})

test('several moves in one frame only send the newest position', () => {
  const sent = []
  const clock = new ManualClock()
  const queue = new PointerInputQueue((events) => sent.push(events), clock)

  queue.move({ x: 0.1, y: 0.1 })
  queue.move({ x: 0.2, y: 0.2 })
  queue.move({ x: 0.3, y: 0.3 })
  clock.frame()

  assert.deepEqual(sent, [[{ k: 'move', x: 0.3, y: 0.3 }]])
})

test('a press drops the stale hover position and sends move plus down', () => {
  const sent = []
  const clock = new ManualClock()
  const queue = new PointerInputQueue((events) => sent.push(events), clock)

  queue.move({ x: 0.1, y: 0.1 })
  queue.press({ x: 0.4, y: 0.5 }, 1)
  // The scheduled frame was cancelled; running it must not replay the hover.
  clock.frame()

  assert.deepEqual(sent, [
    [
      { k: 'move', x: 0.4, y: 0.5 },
      { k: 'button', button: 1, down: true },
    ],
  ])
})

test('down and up each happen once across a coalesced drag', () => {
  const { queue, clock, events } = recorder()

  queue.press({ x: 0.05, y: 0.05 }, 1)
  for (let i = 0; i < 200; i += 1) {
    queue.move({ x: i / 200, y: i / 200 })
    if (i % 8 === 7) clock.frame()
  }
  queue.release([1])
  clock.frame()

  assert.equal(
    events().filter((event) => event.k === 'button' && event.down).length,
    1,
  )
  assert.equal(
    events().filter((event) => event.k === 'button' && !event.down).length,
    1,
  )
})

test('a release flushes the final position before lifting the button', () => {
  const { queue, clock, events } = recorder()

  queue.press({ x: 0.1, y: 0.1 }, 1)
  queue.move({ x: 0.8, y: 0.9 })
  queue.release([1])
  // The queued frame was cancelled, so nothing can arrive after the release.
  clock.frame()

  assert.deepEqual(events(), [
    { k: 'move', x: 0.1, y: 0.1 },
    { k: 'button', button: 1, down: true },
    { k: 'move', x: 0.8, y: 0.9 },
    { k: 'button', button: 1, down: false },
  ])
})

test('releasing twice sends each button-up once', () => {
  const { queue, events } = recorder()

  queue.press({ x: 0.5, y: 0.5 }, 1)
  queue.release([1])
  const before = events().length
  queue.release([])
  assert.equal(events().length, before)
})

test('an empty release still delivers the final position', () => {
  const { queue, events } = recorder()

  queue.move({ x: 0.25, y: 0.75 })
  queue.release([])
  assert.deepEqual(events(), [{ k: 'move', x: 0.25, y: 0.75 }])
})

test('closing cancels the queued frame and ignores later moves', () => {
  const { queue, clock, events } = recorder()

  queue.move({ x: 0.5, y: 0.5 })
  queue.close()
  clock.frame()
  queue.move({ x: 0.6, y: 0.6 })
  clock.frame()

  assert.deepEqual(events(), [])
  assert.equal(clock.pending, 0)
})
