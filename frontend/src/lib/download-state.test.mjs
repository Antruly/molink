// State machine for the pull-driven download (issue #91).
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  acceptDownloadChunk,
  acceptDownloadChunkReason,
  downloadComplete,
  downloadChunkErrorDetail,
  downloadProgressDetail,
  downloadSinkFor,
  downloadStartDetail,
  eofOutcome,
} from './download-state.ts'

function progress(size, received = 0) {
  return { size, received, eofSeen: false }
}

test('chunks are counted in order and reject with a reason', () => {
  const state = progress(1024)
  assert.equal(acceptDownloadChunkReason(state, 0, 256), null)
  assert.equal(state.received, 256)
  assert.equal(acceptDownloadChunk(state, 256, 256), true)
  assert.equal(state.received, 512)
  // The wire delivered a byte nobody asked for.
  assert.equal(acceptDownloadChunkReason(state, 0, 256), 'order')
  assert.equal(acceptDownloadChunkReason(state, 512, 0), 'order')
  // More than the host declared.
  assert.equal(acceptDownloadChunkReason(state, 512, 513), 'overflow')
  // A transfer already on its way out swallows the byte without counting it.
  assert.equal(acceptDownloadChunkReason(state, 512, 256), null)
  state.cancelled = true
  assert.equal(acceptDownloadChunkReason(state, 768, 256), 'cancelled')
  assert.equal(state.received, 768)
  assert.equal(downloadComplete(state), false)
})

test('a transfer is complete only with eof and every byte', () => {
  const state = progress(512)
  assert.equal(downloadComplete(state), false)
  state.eofSeen = true
  assert.equal(downloadComplete(state), false)
  assert.equal(acceptDownloadChunk(state, 0, 512), true)
  assert.equal(downloadComplete(state), true)
  state.cancelled = true
  assert.equal(downloadComplete(state), false)
})

test('eof keeps waiting through the grace window', () => {
  const state = progress(256)
  state.eofSeen = true
  // The end marker overtook the final chunk: waiting, not incomplete.
  assert.equal(eofOutcome(state, 1_000, 1_100, 30_000), 'waiting')
  assert.equal(eofOutcome(state, 1_000, 30_999, 30_000), 'waiting')
  assert.equal(eofOutcome(state, 1_000, 31_000, 30_000), 'incomplete')
  // Once every byte landed (after eof) the transfer is complete at once.
  assert.equal(acceptDownloadChunk(state, 0, 256), true)
  assert.equal(eofOutcome(state, 1_000, 31_000, 30_000), 'complete')
  // No eof marker yet: keep waiting.
  state.eofSeen = false
  assert.equal(eofOutcome(state, 0, 60_000, 30_000), 'waiting')
})

test('download log lines are bounded and control characters are stripped', () => {
  const clean = downloadStartDetail('blob', 'report\u0007.q1  '.repeat(30), 50)
  assert.match(clean, /^mode=blob name=/)
  assert.ok(clean.length <= 200)
  assert.ok(!clean.includes('\u0007'))
  const progressLine = downloadProgressDetail('fs', 256, 1024)
  assert.equal(progressLine, 'mode=fs bytes=256 of 1024')
  const errorLine = downloadChunkErrorDetail('chunk', 'order', 512, 1024, 512)
  assert.equal(errorLine, 'mode=chunk reason=order bytes=512 of 1024 wrote=512')
})

test('the sink is derived from what the job actually has', () => {
  assert.equal(
    downloadSinkFor({ stagingFile: true, writable: true }),
    'chunk',
  )
  assert.equal(downloadSinkFor({ stagingFile: false, writable: true }), 'fs')
  assert.equal(downloadSinkFor({ stagingFile: false, writable: false }), 'blob')
})
