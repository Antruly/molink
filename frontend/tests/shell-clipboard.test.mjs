import assert from 'node:assert/strict'
import test from 'node:test'
import {
  CLIPBOARD_ERROR_BACKGROUND,
  parseClipboardResponse,
  readLocalClipboardText,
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
