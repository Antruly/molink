import assert from 'node:assert/strict'
import test from 'node:test'
import {
  CLIPBOARD_ERROR_BACKGROUND,
  imageClipboardWritable,
  parseClipboardResponse,
  readLocalClipboardText,
  writeLocalClipboardImage,
  writeLocalClipboardText,
} from '../src/lib/shell-clipboard.ts'

test('a successful read response exposes ok and text', () => {
  assert.deepEqual(parseClipboardResponse('{"ok":true,"text":"hello"}'), {
    ok: true,
    text: 'hello',
    error: null,
  })
})

test('an empty clipboard is still a successful read', () => {
  assert.deepEqual(parseClipboardResponse('{"ok":true,"text":""}'), {
    ok: true,
    text: '',
    error: null,
  })
  // A missing text field is treated as empty, not as a corrupt response.
  assert.deepEqual(parseClipboardResponse('{"ok":true}'), {
    ok: true,
    text: '',
    error: null,
  })
})

test('a native failure carries its error code and never text', () => {
  assert.deepEqual(
    parseClipboardResponse('{"ok":false,"error":"background"}'),
    { ok: false, text: '', error: 'background' },
  )
  assert.deepEqual(parseClipboardResponse('{"ok":false}'), {
    ok: false,
    text: '',
    error: 'unknown',
  })
})

test('malformed responses fail closed', () => {
  for (const raw of ['', '   ', 'not json', '[]', 'null', '42', '"ok"']) {
    assert.equal(parseClipboardResponse(raw).ok, false, raw)
    assert.equal(parseClipboardResponse(raw).error, 'malformed', raw)
  }
  assert.equal(parseClipboardResponse(undefined).ok, false)
  assert.equal(parseClipboardResponse({ ok: true }).ok, false)
})

test('the bridge is used for reads and writes when present', async () => {
  const calls = []
  globalThis.window = {
    MolinkClipboard: {
      getText() {
        calls.push('get')
        return '{"ok":true,"text":"from phone"}'
      },
      setText(text) {
        calls.push(`set:${text}`)
        return '{"ok":true}'
      },
    },
  }
  try {
    assert.equal(await readLocalClipboardText(), 'from phone')
    assert.equal(await writeLocalClipboardText('to phone'), true)
    assert.deepEqual(calls, ['get', 'set:to phone'])
  } finally {
    delete globalThis.window
  }
})

test('a background read rejects with the Android 10+ error', async () => {
  globalThis.window = {
    MolinkClipboard: {
      getText: () => '{"ok":false,"error":"background"}',
      setText: () => '{"ok":true}',
    },
  }
  try {
    await assert.rejects(readLocalClipboardText(), {
      message: CLIPBOARD_ERROR_BACKGROUND,
    })
  } finally {
    delete globalThis.window
  }
})

test('a refused write returns false instead of throwing', async () => {
  globalThis.window = {
    MolinkClipboard: {
      getText: () => '{"ok":true,"text":""}',
      setText: () => '{"ok":false,"error":"untrusted"}',
    },
  }
  try {
    assert.equal(await writeLocalClipboardText('x'), false)
  } finally {
    delete globalThis.window
  }
})

test('an image write needs a secure context and ClipboardItem', () => {
  // `navigator` is a getter on the Node global: define it, do not assign.
  const savedNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  try {
    Object.defineProperty(globalThis, 'navigator', {
      value: { clipboard: { write: () => Promise.resolve() } },
      configurable: true,
    })
    globalThis.ClipboardItem = function ClipboardItem() {}
    // Plain http on a LAN address: `navigator.clipboard` is not there in a real
    // browser, and the page must not offer an image path either.
    globalThis.window = { isSecureContext: false }
    assert.equal(imageClipboardWritable(), false)
    globalThis.window = { isSecureContext: true }
    assert.equal(imageClipboardWritable(), true)
    // The Android bridge has one text slot, so it never qualifies.
    globalThis.window = {
      isSecureContext: true,
      MolinkClipboard: { getText: () => '{}', setText: () => '{}' },
    }
    assert.equal(imageClipboardWritable(), false)
    delete globalThis.ClipboardItem
    globalThis.window = { isSecureContext: true }
    assert.equal(imageClipboardWritable(), false)
  } finally {
    if (savedNavigator) Object.defineProperty(globalThis, 'navigator', savedNavigator)
    else delete globalThis.navigator
    delete globalThis.ClipboardItem
    delete globalThis.window
  }
})

test('an insecure page names the reason instead of throwing blind', async () => {
  globalThis.window = { isSecureContext: false }
  try {
    await assert.rejects(
      writeLocalClipboardImage(new Uint8Array([0x89, 0x50]), ''),
      { message: 'remote_clipboard_browser_insecure' },
    )
  } finally {
    delete globalThis.window
  }
})
