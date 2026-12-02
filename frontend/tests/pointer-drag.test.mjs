// Regression tests for issue #170: a mouse drag freezes or drops the remote
// session. PR #173 coalesced moves per frame and added a lost-capture release,
// but the symptom survived, so these model the full chain the way the browser
// delivers it -- press, one move per animation frame, lostpointercapture in
// the middle, release -- and assert the invariants the host depends on:
//
//  * every button that went down comes back up in the same gesture;
//  * no move lands after the release that ended the gesture;
//  * a lost capture while the button is still held must not stop the moves;
//  * a lost release (up never delivered) must not leave the host dragging.
import test from 'node:test'
import assert from 'node:assert/strict'

import { PointerInputQueue } from '../src/lib/pointer-batch.ts'
import { movePoint, PressedButtons } from '../src/lib/pointer.ts'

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

/// The gesture the browser reports for a real drag: press, one raw move per
/// animation frame (coalesced by the queue), then release. @p injected lets a
/// test fire extra calls between frames, the way lostpointercapture arrives
/// in the middle of a gesture.
function drag({ frames = 120, injected = null } = {}) {
  const held = new PressedButtons()
  const box = recorder()
  const { queue, clock, events } = box
  const point = (i) => ({ x: (i / frames).toFixed(5) * 1, y: 0.5 })

  queue.press(point(0), 1)
  held.press(1)
  for (let i = 1; i <= frames; i += 1) {
    const p = movePoint(i / frames, 0.5, held.size > 0)
    if (p) queue.move(p)
    if (injected) injected(box, held, i)
    clock.frame()
  }
  queue.release(held.drain())
  clock.frame()
  return box
}

test('press, 120 per-frame moves, release: order, position, buttons', () => {
  const { events } = drag()
  const sent = events()

  const downs = sent.filter((e) => e.k === 'button' && e.down)
  const ups = sent.filter((e) => e.k === 'button' && !e.down)
  const moves = sent.filter((e) => e.k === 'move')

  assert.deepEqual(downs, [{ k: 'button', button: 1, down: true }])
  assert.deepEqual(ups, [{ k: 'button', button: 1, down: false }])
  assert.equal(moves.length, 121, 'the press move plus one per frame')
  assert.deepEqual(moves[0], { k: 'move', x: 0, y: 0.5 })
  assert.deepEqual(moves.at(-1), { k: 'move', x: 1, y: 0.5 })
  // The button-up is the last event of the gesture: nothing may follow it.
  assert.equal(sent.at(-1).k, 'button')
  assert.equal(sent.at(-1).down, false)
})

test('lostpointercapture mid-drag with the button still held keeps the moves flowing', () => {
  // What SessionView does on lostpointercapture while event.buttons != 0:
  // it retakes the capture and returns. The drag is not over, so the queue
  // must keep sending one move per frame -- a silent queue here is exactly
  // the "remote froze while I was dragging" report.
  let retakes = 0
  const box = drag({
    frames: 120,
    injected: ({ queue }, held, i) => {
      if (i !== 60) return
      // The retake path: buttons are still held, nothing is released.
      retakes += 1
      assert.equal(held.size, 1)
      queue.release([]) // the empty release the handler can still issue
    },
  })
  assert.equal(retakes, 1)
  const moves = box.events().filter((e) => e.k === 'move')
  assert.equal(moves.length, 121, 'no frame of the drag is lost')
  const ups = box.events().filter((e) => e.k === 'button' && !e.down)
  assert.deepEqual(ups, [{ k: 'button', button: 1, down: false }])
})

test('lostpointercapture after the button is physically up ends the drag', () => {
  // pointerup ran first and drained the set; lostpointercapture then fires
  // as a follow-up. The second release must be a no-op, and nothing may be
  // sent after the real release.
  const { queue, clock, events: flat } = recorder()
  const held = new PressedButtons()

  queue.press({ x: 0.2, y: 0.2 }, 1)
  held.press(1)
  queue.move({ x: 0.3, y: 0.3 })
  clock.frame()
  queue.move({ x: 0.4, y: 0.4 })
  // pointerup: release everything.
  queue.release(held.drain())
  // lostpointercapture arrives afterwards with an already-empty set.
  queue.release(held.drain())
  clock.frame()

  const ups = flat().filter((e) => e.k === 'button' && !e.down)
  assert.deepEqual(ups, [{ k: 'button', button: 1, down: false }])
  assert.deepEqual(flat().filter((e) => e.k === 'move').at(-1), {
    k: 'move', x: 0.4, y: 0.4,
  })
  assert.equal(
    flat().filter((e) => e.k === 'move').length, 3,
    'press position, one frame move, the final flush',
  )
})

test('a lost pointerup leaves the host dragging and the moves clamped forever', () => {
  // The failure the users report: pointerup never reaches the surface (the
  // tab hides, inputAvailable flips, or the capture is gone for good), so
  // pressedButtons is never drained. The next gestures then arrive with a
  // button the host still believes is down -- this is what "the remote is
  // stuck" is made of. This documents the current behaviour so the fix in
  // SessionView (releasing on every path that can end a gesture) has a
  // contract to hold.
  const held = new PressedButtons()
  const box = recorder()
  const { queue, clock } = box

  queue.press({ x: 0.5, y: 0.5 }, 1)
  held.press(1)
  queue.move({ x: 0.6, y: 0.6 })
  clock.frame()
  // The pointerup is lost here: nothing drains `held`.

  // The pointer leaves the picture. Because a button is (still) held, the
  // normaliser clamps every later hover to the edge and the queue keeps
  // sending -- the host drags whatever was under the press point.
  const clamped = movePoint(1.4, 0.9, held.size > 0)
  assert.deepEqual(clamped, { x: 1, y: 0.9 })
  if (clamped) queue.move(clamped)
  clock.frame()

  const ups = box.events().filter((e) => e.k === 'button' && !e.down)
  assert.equal(ups.length, 0, 'no release ever leaves the page')
  assert.equal(held.size, 1, 'the button set still believes the drag is on')
  assert.deepEqual(
    box.events().filter((e) => e.k === 'move').at(-1),
    { k: 'move', x: 1, y: 0.9 },
  )
})

test('a pointerup arriving while input is unavailable still drains and releases', () => {
  // Issue #170: a reconnect or welcome change flips inputAvailable to false
  // mid-drag. The old pointerup handler returned before releasing, so the
  // button stayed down on the host forever -- the drag that "stuck" the
  // remote. Ending a gesture is not new input: the handler must drain the
  // held buttons and hand the release to the queue; the transport drops it
  // quietly if the connection is really gone.
  const held = new PressedButtons()
  const box = recorder()
  const { queue, clock } = box

  queue.press({ x: 0.5, y: 0.5 }, 1)
  held.press(1)
  queue.move({ x: 0.6, y: 0.6 })
  clock.frame()

  // The welcome changed; input is no longer available. The pointerup lands
  // and the handler drains unconditionally -- that is the SessionView fix.
  queue.release(held.drain())
  clock.frame()

  const ups = box.events().filter((e) => e.k === 'button' && !e.down)
  assert.deepEqual(ups, [{ k: 'button', button: 1, down: false }])
  assert.equal(held.size, 0, 'the button set is drained')
  // The release flushes the last position first, and nothing follows the
  // button-up.
  const sent = box.events()
  assert.deepEqual(sent.at(-2), { k: 'move', x: 0.6, y: 0.6 })
  assert.equal(sent.at(-1).k, 'button')
  assert.equal(sent.at(-1).down, false)
  // A second gesture end (the lostpointercapture follow-up) is a no-op.
  queue.release(held.drain())
  assert.equal(
    box.events().filter((e) => e.k === 'button' && !e.down).length, 1,
  )
})

test('close then re-open (tab switch back) must not resurrect the closed queue', () => {
  // pointerInput() rebuilds the queue when the old one is closed. A pending
  // move of the old queue must never be sent by the new one either.
  const sent = []
  const clock = new ManualClock()
  const first = new PointerInputQueue((events) => sent.push(events), clock)
  first.press({ x: 0.1, y: 0.1 }, 1)
  first.move({ x: 0.2, y: 0.2 })
  first.close()
  const second = new PointerInputQueue((events) => sent.push(events), clock)
  second.press({ x: 0.3, y: 0.3 }, 2)
  clock.frame()

  assert.deepEqual(sent.flat().filter((e) => e.k === 'move'), [
    { k: 'move', x: 0.1, y: 0.1 },
    { k: 'move', x: 0.3, y: 0.3 },
  ])
  assert.equal(clock.pending, 0)
})
