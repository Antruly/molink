import assert from 'node:assert/strict'
import test from 'node:test'
import {
  clipboardFilesMode,
  isLocalCorePage,
  normalizeOrigin,
  stageableClipboardFile,
  syncableClipboardFiles,
} from '../src/lib/clipboard-local.ts'

test('a remote page never counts as the local core', () => {
  assert.equal(
    isLocalCorePage(false, 'http://192.168.2.20:28418',
                   'http://192.168.2.20:28418'),
    false,
  )
  assert.equal(
    clipboardFilesMode(false, 'http://192.168.2.20:28418',
                       'http://192.168.2.20:28418', true),
    'local-app',
  )
})

test('a loopback page served by the local core is same-origin', () => {
  assert.equal(
    isLocalCorePage(true, 'http://127.0.0.1:28418',
                    'http://127.0.0.1:28418'),
    true,
  )
  assert.equal(
    clipboardFilesMode(true, 'http://127.0.0.1:28418',
                       'http://127.0.0.1:28418', true),
    'auto',
  )
  assert.equal(
    clipboardFilesMode(true, 'http://127.0.0.1:28418',
                       'http://127.0.0.1:28418', false),
    'manual',
  )
})

test('the Vite dev origin is the one allowed cross-origin page', () => {
  assert.equal(
    clipboardFilesMode(true, 'http://localhost:1420',
                       'http://127.0.0.1:28418', true),
    'auto',
  )
  assert.equal(
    clipboardFilesMode(true, 'http://192.168.1.9:1420',
                       'http://127.0.0.1:28418', true),
    'local-app',
  )
})

test('origins are compared after normalisation', () => {
  assert.equal(normalizeOrigin('http://127.0.0.1:28418/'), 'http://127.0.0.1:28418')
  assert.equal(
    clipboardFilesMode(true, 'http://127.0.0.1:28418/',
                       'http://127.0.0.1:28418', true),
    'auto',
  )
})

test('an empty file is staged, a directory is not', () => {
  assert.equal(stageableClipboardFile({ size: 5 }), true)
  // `.gitkeep`, an empty log: size 0 but a real file the user copied.
  assert.equal(stageableClipboardFile({ size: 0 }), true)
  assert.equal(stageableClipboardFile({ size: 0, is_dir: true }), false)
  // A directory must be refused even if the size is not 0.
  assert.equal(stageableClipboardFile({ size: 5, is_dir: true }), false)
  assert.equal(stageableClipboardFile({ size: -1 }), false)
  assert.equal(stageableClipboardFile({ size: 1.5 }), false)
  assert.equal(stageableClipboardFile({ size: '0' }), false)
  assert.equal(stageableClipboardFile({}), false)
})

test('the poll keeps empty files and drops echo entries and directories', () => {
  const files = [
    { id: 'notes', name: 'notes.txt', size: 12, echo: false },
    { id: 'keep', name: '.gitkeep', size: 0, echo: false },
    { id: 'echo', name: 'staged.txt', size: 3, echo: true },
    { id: 'dir', name: 'folder', size: 0, is_dir: true },
  ]
  assert.deepEqual(
    syncableClipboardFiles(files).map((file) => file.id),
    ['notes', 'keep'],
  )
  // A selection made only of empty files still travels.
  assert.equal(
    syncableClipboardFiles([
      { id: 'a', name: '.gitkeep', size: 0 },
      { id: 'b', name: 'empty.log', size: 0 },
    ]).length,
    2,
  )
})
