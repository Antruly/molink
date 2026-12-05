// What each tab declares in its hello. The host gates clipboard and file
// traffic per connection (§4.1.3), so a page that under-declares loses its
// own features, and a page that over-declares keeps gates it never uses.
import test from 'node:test'
import assert from 'node:assert/strict'

import { channelsForIntent } from './session-intent.ts'

/// The host's vocabulary, spelled exactly as `read_hello_channels` matches it.
const KNOWN = [
  'video',
  'audio',
  'input',
  'clipboard',
  'files',
  'chat',
  'terminal',
]

test('a desktop tab keeps every channel its drawers and clipboard need', () => {
  assert.deepEqual(channelsForIntent('desktop'), [
    'video',
    'audio',
    'input',
    'clipboard',
    'files',
    'chat',
    'terminal',
  ])
})

test('a missing or unknown intent is a desktop session', () => {
  assert.deepEqual(channelsForIntent(undefined), channelsForIntent('desktop'))
  assert.deepEqual(channelsForIntent('nonsense'), channelsForIntent('desktop'))
  assert.deepEqual(channelsForIntent(null), channelsForIntent('desktop'))
})

test('the files tab takes files plus the clipboard file queue', () => {
  // The panel lists what was copied on the host and downloads it through
  // clipboard-pull, so files alone would blank that section.
  assert.deepEqual(channelsForIntent('files'), ['files', 'clipboard'])
})

test('the chat tab takes chat plus files for attachments', () => {
  assert.deepEqual(channelsForIntent('chat'), ['chat', 'files'])
})

test('the terminal tab takes nothing but the terminal', () => {
  assert.deepEqual(channelsForIntent('terminal'), ['terminal'])
})

test('every declared name is one the host knows, without duplicates', () => {
  for (const intent of ['desktop', 'files', 'chat', 'terminal', undefined]) {
    const names = channelsForIntent(intent)
    assert.equal(new Set(names).size, names.length, `${intent}: duplicate`)
    for (const name of names) {
      assert.ok(KNOWN.includes(name), `${intent}: unknown channel ${name}`)
    }
  }
})

test('only the desktop page declares audio', () => {
  // The desktop speaker button streams host audio; no panel page has a
  // player, so declaring it there would promise a channel nothing consumes.
  assert.ok(channelsForIntent('desktop').includes('audio'))
  for (const intent of ['files', 'chat', 'terminal']) {
    assert.ok(!channelsForIntent(intent).includes('audio'), `${intent}: audio`)
  }
  assert.ok(!channelsForIntent('files').includes('video'))
  assert.ok(!channelsForIntent('files').includes('terminal'))
  assert.ok(!channelsForIntent('terminal').includes('files'))
  assert.ok(!channelsForIntent('terminal').includes('clipboard'))
})
