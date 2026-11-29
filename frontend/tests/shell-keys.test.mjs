import assert from 'node:assert/strict'
import test from 'node:test'
import {
  dispatchShellKey,
  installShellKeys,
  normalizeShellModifiers,
  shellKeyDescriptor,
  shellKeyPlan,
} from '../src/lib/shell-keys.ts'

// Node has Event/EventTarget but no KeyboardEvent; the dispatcher only reads
// the fields copied here.
if (typeof globalThis.KeyboardEvent === 'undefined') {
  globalThis.KeyboardEvent = class KeyboardEvent extends Event {
    constructor(type, init = {}) {
      super(type, init)
      this.key = init.key ?? ''
      this.code = init.code ?? ''
      this.ctrlKey = init.ctrlKey ?? false
      this.altKey = init.altKey ?? false
      this.shiftKey = init.shiftKey ?? false
      this.metaKey = init.metaKey ?? false
    }
  }
}

const codes = (plan) => plan.map((stroke) => stroke.code)

test('no modifier degrades to a plain key press', () => {
  const plan = shellKeyPlan([], 'c')
  assert.deepEqual(codes(plan), ['KeyC', 'KeyC'])
  assert.deepEqual(
    plan.map((stroke) => stroke.type),
    ['keydown', 'keyup'],
  )
  for (const stroke of plan) {
    assert.equal(stroke.ctrlKey, false)
    assert.equal(stroke.altKey, false)
    assert.equal(stroke.shiftKey, false)
    assert.equal(stroke.metaKey, false)
  }
  assert.equal(plan[0].key, 'c')
})

test('Ctrl+C presses and releases the real modifier codes', () => {
  const plan = shellKeyPlan(['ctrl'], 'c')
  // The forwarding path sends one code per event, so the modifier key must be
  // a real event, not only a ctrlKey flag on the main key.
  assert.deepEqual(codes(plan), [
    'ControlLeft',
    'KeyC',
    'KeyC',
    'ControlLeft',
  ])
  assert.deepEqual(
    plan.map((stroke) => stroke.type),
    ['keydown', 'keydown', 'keyup', 'keyup'],
  )
  assert.equal(plan[0].key, 'Control')
  assert.equal(plan[1].ctrlKey, true)
  assert.equal(plan[2].ctrlKey, true)
  assert.equal(plan[3].ctrlKey, false)
})

test('Ctrl+Shift+Esc releases modifiers in reverse order', () => {
  const plan = shellKeyPlan(['ctrl', 'shift'], 'Escape')
  assert.deepEqual(codes(plan), [
    'ControlLeft',
    'ShiftLeft',
    'Escape',
    'Escape',
    'ShiftLeft',
    'ControlLeft',
  ])
  assert.equal(plan[2].ctrlKey, true)
  assert.equal(plan[2].shiftKey, true)
  // Escape is released while both modifiers are still held.
  assert.equal(plan[3].ctrlKey, true)
  assert.equal(plan[3].shiftKey, true)
  assert.equal(plan[4].shiftKey, false)
  assert.equal(plan[4].ctrlKey, true)
})

test('win is the meta key; aliases and order are normalised', () => {
  assert.deepEqual(normalizeShellModifiers(['Win']), ['meta'])
  assert.deepEqual(
    normalizeShellModifiers(['shift', 'Control', 'bogus', 'shift']),
    ['ctrl', 'shift'],
  )
  const plan = shellKeyPlan(['cmd'], 'v')
  assert.deepEqual(codes(plan), ['MetaLeft', 'KeyV', 'KeyV', 'MetaLeft'])
  assert.equal(plan[1].metaKey, true)
})

test('shifted letters report the uppercase key but keep the physical code', () => {
  const descriptor = shellKeyDescriptor('c', true)
  assert.deepEqual(descriptor, { key: 'C', code: 'KeyC' })
  const plan = shellKeyPlan(['shift'], 'c')
  assert.equal(plan[1].key, 'C')
  assert.equal(plan[1].shiftKey, true)
})

test('toolbar labels map to browser keys and codes', () => {
  assert.deepEqual(shellKeyDescriptor('↑'), { key: 'ArrowUp', code: 'ArrowUp' })
  assert.deepEqual(shellKeyDescriptor('↓'), { key: 'ArrowDown', code: 'ArrowDown' })
  assert.deepEqual(shellKeyDescriptor('←'), { key: 'ArrowLeft', code: 'ArrowLeft' })
  assert.deepEqual(shellKeyDescriptor('→'), { key: 'ArrowRight', code: 'ArrowRight' })
  assert.deepEqual(shellKeyDescriptor('Esc'), { key: 'Escape', code: 'Escape' })
  assert.deepEqual(shellKeyDescriptor('Tab'), { key: 'Tab', code: 'Tab' })
  assert.deepEqual(shellKeyDescriptor('Enter'), { key: 'Enter', code: 'Enter' })
  assert.deepEqual(shellKeyDescriptor('⌫'), { key: 'Backspace', code: 'Backspace' })
})

test('unknown keys and empty labels produce no plan', () => {
  assert.deepEqual(shellKeyPlan([], ''), [])
  assert.deepEqual(shellKeyPlan([], '   '), [])
  assert.deepEqual(shellKeyPlan(['ctrl'], 'NotAKey'), [])
  assert.equal(shellKeyDescriptor(null), null)
})

test('installShellKeys exposes molinkKeys once and dispatches the plan', () => {
  const events = []
  const target = {
    dispatchEvent(event) {
      events.push(event)
      return true
    },
  }
  const fakeWindow = {
    document: {
      activeElement: target,
      body: null,
      documentElement: null,
    },
  }
  installShellKeys(fakeWindow)
  const installed = fakeWindow.molinkKeys
  assert.equal(typeof installed, 'function')
  installShellKeys(fakeWindow)
  assert.equal(fakeWindow.molinkKeys, installed)

  assert.equal(installed(['ctrl'], 'c'), true)
  assert.deepEqual(
    events.map((event) => `${event.type}:${event.code}`),
    ['keydown:ControlLeft', 'keydown:KeyC', 'keyup:KeyC', 'keyup:ControlLeft'],
  )
  assert.equal(events.every((event) => event.bubbles), true)
})

test('dispatchShellKey falls back to body when nothing is focused', () => {
  const events = []
  const doc = {
    activeElement: null,
    body: {
      dispatchEvent(event) {
        events.push(event)
        return true
      },
    },
    documentElement: null,
  }
  assert.equal(dispatchShellKey([], 'Tab', doc), true)
  assert.equal(events.length, 2)
  assert.equal(events[0].code, 'Tab')
  assert.equal(dispatchShellKey([], 'Bogus', doc), false)
})
