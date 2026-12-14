import assert from 'node:assert/strict'
import test from 'node:test'
import {
  richClipboardWritable,
  writeLocalClipboardRichText,
  writeLocalClipboardText,
} from '../src/lib/shell-clipboard.ts'

/// Minimal `ClipboardItem` stand-in: records the flavours and reads the blobs
/// back as text, which is what the real API hands to the OS clipboard.
class FakeClipboardItem {
  static calls = []

  constructor(entries) {
    this.entries = entries
  }

  async text(type) {
    return this.entries[type].text()
  }
}

function installClipboard({ write, writeText } = {}) {
  const calls = { write: [], writeText: [] }
  globalThis.ClipboardItem = FakeClipboardItem
  setNavigator({
    clipboard: {
      async write(items) {
        calls.write.push(items)
        if (write) await write(items)
      },
      async writeText(text) {
        calls.writeText.push(text)
        if (writeText) await writeText(text)
      },
      async readText() {
        return ''
      },
    },
  })
  return calls
}

/// Node's `navigator` is a getter-only global, so the tests install their own
/// through the property descriptor instead of assigning to it.
function setNavigator(value) {
  Object.defineProperty(globalThis, 'navigator', {
    value,
    configurable: true,
    writable: true,
  })
}

function cleanup() {
  delete globalThis.ClipboardItem
  delete globalThis.navigator
  delete globalThis.window
}

test('rich text publishes both flavours in one item', async () => {
  const calls = installClipboard()
  try {
    const html = '<p><b>molink</b> <i>rich</i></p>'
    assert.equal(await writeLocalClipboardRichText('molink rich', html), true)
    assert.equal(calls.write.length, 1)
    assert.equal(calls.writeText.length, 0)
    const item = calls.write[0][0]
    assert.deepEqual(Object.keys(item.entries).sort(), [
      'text/html',
      'text/plain',
    ])
    assert.equal(await item.text('text/html'), html)
    assert.equal(await item.text('text/plain'), 'molink rich')
    assert.equal(item.entries['text/html'].type, 'text/html')
    assert.equal(item.entries['text/plain'].type, 'text/plain')
  } finally {
    cleanup()
  }
})

test('without html the plain write is used, not an html item', async () => {
  const calls = installClipboard()
  try {
    assert.equal(await writeLocalClipboardRichText('plain only', ''), true)
    assert.equal(calls.write.length, 0)
    assert.deepEqual(calls.writeText, ['plain only'])
  } finally {
    cleanup()
  }
})

test('a refused html write falls back to the text', async () => {
  const calls = installClipboard({
    write: () => {
      throw new Error('NotAllowedError')
    },
  })
  try {
    assert.equal(await writeLocalClipboardRichText('kept', '<b>kept</b>'), true)
    assert.equal(calls.write.length, 1)
    assert.deepEqual(calls.writeText, ['kept'])
  } finally {
    cleanup()
  }
})

test('a browser without ClipboardItem keeps the text path', async () => {
  const calls = installClipboard()
  delete globalThis.ClipboardItem
  try {
    assert.equal(richClipboardWritable(), false)
    assert.equal(await writeLocalClipboardRichText('x', '<b>x</b>'), true)
    assert.equal(calls.write.length, 0)
    assert.deepEqual(calls.writeText, ['x'])
  } finally {
    cleanup()
  }
})

test('the Android bridge keeps its single text slot', async () => {
  const written = []
  globalThis.ClipboardItem = FakeClipboardItem
  setNavigator({
    clipboard: {
      write: async () => {
        throw new Error('the bridge has no html slot')
      },
      writeText: async () => {
        throw new Error('the page is not a secure context')
      },
    },
  })
  globalThis.window = {
    MolinkClipboard: {
      getText: () => '{"ok":true,"text":""}',
      setText: (text) => {
        written.push(text)
        return '{"ok":true}'
      },
    },
  }
  try {
    assert.equal(richClipboardWritable(), false)
    assert.equal(await writeLocalClipboardRichText('phone', '<b>phone</b>'), true)
    assert.deepEqual(written, ['phone'])
    // The plain-only helper agrees with the bridge too.
    assert.equal(await writeLocalClipboardText('phone2'), true)
    assert.deepEqual(written, ['phone', 'phone2'])
  } finally {
    cleanup()
  }
})

test('no clipboard API at all is a false, not a throw', async () => {
  delete globalThis.navigator
  try {
    assert.equal(richClipboardWritable(), false)
    assert.equal(await writeLocalClipboardRichText('x', '<b>x</b>'), false)
    assert.equal(await writeLocalClipboardText('x'), false)
  } finally {
    cleanup()
  }
})
