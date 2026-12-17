import assert from 'node:assert/strict'
import test from 'node:test'
import {
  aggregateProgress,
  buildUploadPlan,
  claimUploadOfferReply,
  clearUploadOffset,
  consumeStaleUploadOfferReply,
  consumeSupersededUntaggedOffer,
  downloadBlockReason,
  downloadModeFor,
  fileUploadRequestToken,
  loadFileSort,
  parseFileSort,
  saveFileSort,
  sortFileEntries,
  toggleFileSort,
  isFileUploadRequestToken,
  isForeignUploadRequestToken,
  isReservedName,
  isSafeRelativePath,
  isUnsupportedAction,
  loadUploadOffset,
  localEntriesAt,
  normalizeRelativePath,
  noteSupersededUntaggedOffer,
  pruneStaleUploadOffers,
  pruneUploadOffersForEpoch,
  relativeUnder,
  remoteEntryPath,
  safeTargetSegments,
  saveUploadOffset,
  sourceFromInputFiles,
  summarizeTask,
  taskStatusFromChildren,
  uploadBlockReason,
  uploadAttemptLimit,
  uploadConflictName,
  uploadRefusalReason,
  uploadReplyMatchesRequest,
  uploadReplyRequestToken,
  uploadResumeKey,
  uploadRetryLimitReached,
  uploadStaleRetryLimit,
} from '../src/lib/file-transfer.ts'

test('relative paths are normalized and unsafe ones rejected', () => {
  assert.equal(normalizeRelativePath('a\\b\\c.txt'), 'a/b/c.txt')
  assert.equal(normalizeRelativePath('./a//b/'), 'a/b')
  assert.equal(isSafeRelativePath('photos/2024/a.jpg'), true)
  assert.equal(isSafeRelativePath('照片/旅行/海.jpg'), true)
  assert.equal(isSafeRelativePath('a.txt'), true)
  assert.equal(isSafeRelativePath('/etc/passwd'), false)
  assert.equal(isSafeRelativePath('\\\\server\\share\\x'), false)
  assert.equal(isSafeRelativePath('C:\\Windows\\x'), false)
  assert.equal(isSafeRelativePath('c:/temp/x'), false)
  assert.equal(isSafeRelativePath('../up'), false)
  assert.equal(isSafeRelativePath('a/../../b'), false)
  assert.equal(normalizeRelativePath('a//b'), 'a/b')
  assert.equal(isSafeRelativePath(normalizeRelativePath('a//b')), true)
  assert.equal(isSafeRelativePath(''), false)
})

test('reserved device names are recognised with or without a suffix', () => {
  for (const name of ['CON', 'con', 'CON.txt', 'nul', 'Com1.log', 'LPT9']) {
    assert.equal(isReservedName(name), true, name)
  }
  for (const name of ['console', 'COM0', 'LPT10', 'auxiliary', 'a.txt']) {
    assert.equal(isReservedName(name), false, name)
  }
})

test('local listing shows one level of a flat tree', () => {
  const files = [
    { path: 'photos/2024/a.jpg', size: 10 },
    { path: 'photos/2024/b.jpg', size: 20 },
    { path: 'photos/notes.txt', size: 5 },
  ]
  const dirs = ['photos', 'photos/2024', 'photos/empty']
  const root = localEntriesAt(files, dirs, 'photos')
  assert.deepEqual(
    root.map((entry) => [entry.name, entry.dir]),
    [['2024', true], ['empty', true], ['notes.txt', false]],
  )
  const nested = localEntriesAt(files, dirs, 'photos/2024')
  assert.equal(nested.length, 2)
  assert.equal(nested[1].size, 20)
  assert.equal(localEntriesAt(files, dirs, '').length, 1)
})

test('a folder selection expands recursively and keeps empty folders', () => {
  const files = [
    { path: 'photos/2024/a.jpg', size: 10 },
    { path: 'photos/2024/b.jpg', size: 20 },
    { path: 'photos/notes.txt', size: 5 },
    { path: 'other/c.txt', size: 7 },
  ]
  const dirs = ['photos', 'photos/2024', 'photos/empty', 'other']
  const plan = buildUploadPlan(files, dirs, [
    { path: 'photos', dir: true },
  ])
  assert.deepEqual(
    plan.files.map((file) => file.path),
    ['photos/2024/a.jpg', 'photos/2024/b.jpg', 'photos/notes.txt'],
  )
  assert.deepEqual(plan.dirs, ['photos/empty'])
  assert.equal(plan.totalBytes, 35)
  assert.equal(plan.skipped, 0)

  const single = buildUploadPlan(files, dirs, [
    { path: 'photos/2024/b.jpg', dir: false },
  ])
  assert.deepEqual(single.files.map((file) => file.path), ['photos/2024/b.jpg'])
  assert.deepEqual(single.dirs, [])
  assert.equal(single.totalBytes, 20)
})

test('an empty folder is sent as a mkdir, unsafe names are skipped', () => {
  const plan = buildUploadPlan([], ['photos', 'photos/empty'], [
    { path: 'photos', dir: true },
  ])
  assert.deepEqual(plan.files, [])
  assert.deepEqual(plan.dirs, ['photos', 'photos/empty'])
  assert.equal(plan.totalBytes, 0)

  const skipped = buildUploadPlan(
    [{ path: '../secret', size: 1 }, { path: 'ok.txt', size: 2 }],
    [],
    [{ path: '../secret', dir: false }, { path: 'missing.txt', dir: false }],
  )
  assert.deepEqual(skipped.files.map((file) => file.path), [])
  assert.equal(skipped.skipped, 2)
})

test('overlapping selections are de-duplicated', () => {
  const plan = buildUploadPlan(
    [{ path: 'a/b.txt', size: 3 }],
    ['a'],
    [{ path: 'a', dir: true }, { path: 'a/b.txt', dir: false }],
  )
  assert.deepEqual(plan.files.map((file) => file.path), ['a/b.txt'])
  assert.equal(plan.totalBytes, 3)
})

test('aggregate progress counts files, bytes and failures', () => {
  const children = [
    { size: 100, progress: 100, status: 'done' },
    { size: 100, progress: 50, status: 'running' },
    { size: 50, progress: 0, status: 'queued' },
    { size: 20, progress: 20, status: 'error' },
  ]
  const progress = aggregateProgress(children)
  assert.equal(progress.totalFiles, 4)
  assert.equal(progress.doneFiles, 1)
  assert.equal(progress.failedFiles, 1)
  assert.equal(progress.totalBytes, 270)
  assert.equal(progress.doneBytes, 170)
  assert.equal(progress.percent, 63)

  const done = aggregateProgress([
    { size: 0, progress: 0, status: 'done' },
    { size: 0, progress: 0, status: 'done' },
  ])
  assert.equal(done.percent, 100)

  assert.equal(
    taskStatusFromChildren(children, false),
    'running',
  )
  assert.equal(
    taskStatusFromChildren(
      [{ size: 1, progress: 0, status: 'cancelled' },
       { size: 1, progress: 1, status: 'done' }],
      true,
    ),
    'cancelled',
  )
  assert.equal(
    taskStatusFromChildren(
      [{ size: 1, progress: 1, status: 'error' }],
      false,
    ),
    'error',
  )
  assert.equal(
    taskStatusFromChildren(
      [{ size: 1, progress: 1, status: 'done' }],
      false,
    ),
    'done',
  )
})

test('the action buttons explain why they are disabled', () => {
  assert.equal(
    uploadBlockReason({
      selected: 0, remotePath: '/home/u', hasSource: true, busy: false,
    }),
    'no-selection',
  )
  assert.equal(
    uploadBlockReason({
      selected: 1, remotePath: '', hasSource: true, busy: false,
    }),
    'no-target',
  )
  assert.equal(
    uploadBlockReason({
      selected: 1, remotePath: '/home/u', hasSource: false, busy: false,
    }),
    'no-source',
  )
  assert.equal(
    uploadBlockReason({
      selected: 1, remotePath: '/home/u', hasSource: true, busy: false,
    }),
    null,
  )
  assert.equal(downloadBlockReason({ selected: 0, busy: false }), 'no-selection')
  assert.equal(downloadBlockReason({ selected: 2, busy: false }), null)
})

test('a remote page without the directory picker drops the structure', () => {
  const secure = {
    isSecureContext: true,
    showSaveFilePicker: () => undefined,
    showDirectoryPicker: () => undefined,
  }
  assert.equal(downloadModeFor(secure), 'directory')
  assert.equal(downloadModeFor({ ...secure, isSecureContext: false }), 'files-only')
  assert.equal(downloadModeFor({ isSecureContext: true }), 'files-only')
})

test('the receive button knows about the browser and the local target', () => {
  assert.equal(
    downloadBlockReason({
      selected: 1, busy: false, mode: 'files-only', hasTarget: true,
    }),
    'unsupported',
  )
  assert.equal(
    downloadBlockReason({
      selected: 1, busy: false, mode: 'directory', hasTarget: false,
    }),
    'no-target',
  )
  assert.equal(
    downloadBlockReason({
      selected: 1, busy: false, mode: 'directory', hasTarget: true,
    }),
    null,
  )
  assert.equal(
    downloadBlockReason({
      selected: 0, busy: false, mode: 'files-only', hasTarget: false,
    }),
    'no-selection',
  )
  assert.equal(
    downloadBlockReason({
      selected: 1, busy: true, mode: 'directory', hasTarget: true,
    }),
    'busy',
  )
})

test('a remote path maps to a relative local tree on both separators', () => {
  assert.equal(
    relativeUnder('/home/u/mLT', '/home/u/mLT/sub1/a.txt'),
    'sub1/a.txt',
  )
  assert.equal(
    relativeUnder('C:\\Users\\A\\mLT', 'C:\\Users\\A\\mLT\\sub1\\a.txt'),
    'sub1/a.txt',
  )
  assert.equal(
    relativeUnder('C:\\Users\\A\\mLT', 'c:\\users\\a\\mlt\\sub1\\a.txt'),
    'sub1/a.txt',
  )
  assert.equal(relativeUnder('/home/u/mLT', '/home/u/mLT'), '')
  assert.equal(relativeUnder('/home/u/mLT', '/home/u/other.txt'), null)
  assert.equal(relativeUnder('/home/u/mLT', '/home/u/mLT2/a.txt'), null)
  assert.equal(relativeUnder('', '/home/u/a.txt'), '/home/u/a.txt')
})

test('an old host is recognised from its file-action error', () => {
  assert.equal(isUnsupportedAction('bad_file_action', ''), true)
  assert.equal(isUnsupportedAction('', 'unknown file action: mkdir'), true)
  assert.equal(isUnsupportedAction('bad_action', ''), true)
  assert.equal(isUnsupportedAction('', 'could not create the folder'), false)
  assert.equal(isUnsupportedAction(undefined, undefined), false)
})

test('task summaries keep failures, cancellations and skips apart', () => {
  const summary = summarizeTask([
    { size: 10, progress: 10, status: 'done' },
    { size: 10, progress: 4, status: 'error' },
    { size: 10, progress: 0, status: 'cancelled' },
    { size: 10, progress: 2, status: 'running' },
  ], 2)
  assert.deepEqual(summary, {
    done: 1,
    failed: 1,
    cancelled: 1,
    skipped: 2,
    total: 6,
  })
  assert.deepEqual(summarizeTask([], 0), {
    done: 0,
    failed: 0,
    cancelled: 0,
    skipped: 0,
    total: 0,
  })
})

test('a selected remote folder keeps its own name in the local target', () => {
  const base = 'C:\\Users\\A\\mLT'
  const selected = { name: 'sub1', path: `${base}\\sub1` }
  const child = `${selected.path}\\sub2\\照片.jpg`
  const rel = relativeUnder(base, child)
  assert.equal(rel, 'sub1/sub2/照片.jpg')
  assert.deepEqual(safeTargetSegments(rel, 'file'), [
    'sub1', 'sub2', '照片.jpg',
  ])
  assert.equal(relativeUnder(base, selected.path), 'sub1')
})

test('remote names are sanitized into safe local path segments', () => {
  assert.deepEqual(safeTargetSegments('photos/2024/a.jpg', 'file'), [
    'photos', '2024', 'a.jpg',
  ])
  assert.deepEqual(safeTargetSegments('../../etc/passwd', 'file'), [
    'etc', 'passwd',
  ])
  assert.deepEqual(safeTargetSegments('a:b/c?.txt', 'file'), [
    'a_b', 'c_.txt',
  ])
  assert.deepEqual(safeTargetSegments('', 'file'), ['file'])
})

test('a pathless listing row is rebuilt from its folder, never unknown.bin', () => {
  // Regular listings stop sending absolute paths; the displayed folder is
  // still an absolute host path, so the entry can be reconstructed exactly.
  assert.equal(
    remoteEntryPath('/home/u/docs', { name: 'a.txt' }),
    '/home/u/docs/a.txt',
  )
  assert.equal(
    remoteEntryPath('C:\\Users\\u\\docs', { name: 'a.txt' }),
    'C:\\Users\\u\\docs\\a.txt',
  )
  // A roots row carries its own path, which wins over the synthetic join.
  assert.equal(
    remoteEntryPath('', { name: 'C:', path: 'C:\\' }),
    'C:\\',
  )
  // No invented fallback name: an unusable row yields '' so the caller can
  // report the path problem instead of writing a file called unknown.bin.
  assert.equal(remoteEntryPath('/home/u', { name: '  ' }), '')
})

test('a webkitdirectory FileList becomes a rooted flat tree', () => {
  const make = (name, size) => ({
    file: { name, size },
    path: `photos/2024/${name}`,
  })
  const source = sourceFromInputFiles([make('a.jpg', 3), make('b.jpg', 4)])
  assert.equal(source.rootName, 'photos')
  assert.deepEqual(source.files.map((entry) => entry.path), [
    'photos/2024/a.jpg', 'photos/2024/b.jpg',
  ])
  assert.deepEqual(source.dirs, ['photos', 'photos/2024'])
})

test('a same-name upload reports the name the host saved it under', () => {
  assert.equal(uploadConflictName('a.txt', '/dest/a.txt'), null)
  assert.equal(uploadConflictName('photos/a.txt', '/dest/photos/a.txt'), null)
  assert.equal(
    uploadConflictName('a.txt', '/dest/a (1).txt'),
    'a (1).txt',
  )
  assert.equal(
    uploadConflictName('photos/a.txt', 'C:\\dest\\photos\\a (2).txt'),
    'a (2).txt',
  )
  // An empty or bogus answer cannot invent a rename.
  assert.equal(uploadConflictName('a.txt', ''), null)
  assert.equal(uploadConflictName('', '/dest/a.txt'), null)
})

test('busy blocks uploads until the previous transfer releases the button', () => {
  assert.equal(
    uploadBlockReason({
      selected: 1, remotePath: '/home/u', hasSource: true, busy: true,
    }),
    'busy',
  )
  assert.equal(
    uploadBlockReason({
      selected: 1, remotePath: '/home/u', hasSource: true, busy: false,
    }),
    null,
  )
})


test('upload request tokens stay in the file panel namespace', () => {
  // The shared file channel also carries chat, clipboard and other flows.
  // Only our own tokens may be used to cancel a stale accept/reject.
  assert.equal(fileUploadRequestToken(1), 'u1')
  assert.equal(fileUploadRequestToken(42), 'u42')
  assert.equal(isFileUploadRequestToken(fileUploadRequestToken(7)), true)
  assert.equal(isFileUploadRequestToken('chat-abc-1'), false)
  assert.equal(isFileUploadRequestToken('clipboard-abc-1'), false)
  assert.equal(isFileUploadRequestToken('u'), false)
  assert.equal(isFileUploadRequestToken('u1x'), false)
  assert.equal(isFileUploadRequestToken(''), false)
  assert.equal(isFileUploadRequestToken(undefined), false)
  // Chat and clipboard offers share the channel; their tokens are foreign.
  assert.equal(isForeignUploadRequestToken('chat-abc-1'), true)
  assert.equal(isForeignUploadRequestToken('clipboard-abc-1'), true)
  assert.equal(isForeignUploadRequestToken('u1'), false)
  assert.equal(isForeignUploadRequestToken('unknown-token'), false)
  assert.equal(isForeignUploadRequestToken(undefined), false)
})

test('upload resume offsets remember only a real partial prefix', () => {
  const values = new Map()
  const store = {
    getItem: (key) => values.get(key) ?? null,
    setItem: (key, value) => values.set(key, value),
    removeItem: (key) => values.delete(key),
  }
  const key = uploadResumeKey('host:1', '/dest', 'big.bin', 100)
  assert.equal(loadUploadOffset(store, key, 100), 0)
  saveUploadOffset(store, key, 40, 100)
  assert.equal(loadUploadOffset(store, key, 100), 40)
  // Running the same file again still resumes from the confirmed prefix.
  assert.equal(uploadResumeKey('host:1', '/dest', 'big.bin', 100), key)
  // A different host, destination, name or size never shares the prefix.
  assert.notEqual(uploadResumeKey('host:2', '/dest', 'big.bin', 100), key)
  assert.notEqual(uploadResumeKey('host:1', '/other', 'big.bin', 100), key)
  assert.notEqual(uploadResumeKey('host:1', '/dest', 'other.bin', 100), key)
  assert.notEqual(uploadResumeKey('host:1', '/dest', 'big.bin', 101), key)
  // A complete (or bogus) prefix is dropped instead of being offered as a
  // resume offset on the next upload.
  saveUploadOffset(store, key, 100, 100)
  assert.equal(loadUploadOffset(store, key, 100), 0)
  values.set(key, '100')
  assert.equal(loadUploadOffset(store, key, 100), 0)
  values.set(key, 'not-a-number')
  assert.equal(loadUploadOffset(store, key, 100), 0)
  saveUploadOffset(store, key, 50, 100)
  clearUploadOffset(store, key)
  assert.equal(loadUploadOffset(store, key, 100), 0)
})

test('upload replies match old untagged hosts and reject foreign tokens', () => {
  // Old hosts (0.12.402) omit the request token; accept their reply FIFO.
  // A JSON bridge may spell the missing field as null or blank instead.
  assert.equal(uploadReplyRequestToken(undefined), '')
  assert.equal(uploadReplyRequestToken(null), '')
  assert.equal(uploadReplyRequestToken('   '), '')
  assert.equal(uploadReplyRequestToken('u7'), 'u7')
  assert.equal(uploadReplyMatchesRequest({}, 'u7'), true)
  assert.equal(uploadReplyMatchesRequest({ request: '' }, 'u7'), true)
  assert.equal(uploadReplyMatchesRequest({ request: null }, 'u7'), true)
  assert.equal(uploadReplyMatchesRequest({ request: 'u7' }, 'u7'), true)
  // A tagged reply from another flow on the shared file channel is not ours.
  assert.equal(uploadReplyMatchesRequest({ request: 'u6' }, 'u7'), false)
  assert.equal(uploadReplyMatchesRequest({ request: 'chat-1' }, 'u7'), false)
  // The FIFO ledger treats a null token as untagged too, so an old-host
  // accept still claims its own entry instead of waiting out the timeout.
  const offers = [{ token: 'u7', abandoned: false }]
  assert.equal(
    claimUploadOfferReply(offers, { kind: 'offer', request: 'u7' }, null),
    'active',
  )
  assert.equal(offers.length, 0)
})

test('host refusals keep a readable reason and name sandbox roots', () => {
  assert.equal(
    uploadRefusalReason(
      { action: 'offer', message: 'too many active uploads' },
      'upload_rejected',
    ),
    'too many active uploads',
  )
  // An action-shaped refusal with no message still names a reason.
  assert.equal(
    uploadRefusalReason({ action: 'offer' }, 'upload_rejected'),
    'upload_rejected',
  )
  assert.equal(
    uploadRefusalReason(
      {
        action: 'forbidden_path',
        message: 'write sandbox: path is outside the allowed roots',
        allowed_roots: ['/home/u/moLink', '/tmp/out'],
      },
      'forbidden',
    ),
    'write sandbox: path is outside the allowed roots: /home/u/moLink · /tmp/out',
  )
  assert.equal(
    uploadRefusalReason(
      { action: 'forbidden_path', allowed_roots: ['/home/u/moLink'] },
      'forbidden',
    ),
    'forbidden: /home/u/moLink',
  )
})

test('old-host offer replies advance the FIFO ledger without aborting the next upload', () => {
  // A cancelled/timed-out offer stays in the ledger as abandoned. When the
  // old host's untagged reject arrives with no waiter active, it must pop
  // that entry; otherwise the next upload's accept would cancel the wrong
  // host slot and time out.
  const offers = []
  offers.push({ token: 'u1', abandoned: true })
  claimUploadOfferReply(offers, null, undefined)
  assert.equal(offers.length, 0)

  // An abandoned entry at the head is consumed by its late untagged reject
  // while the next upload's offer is waiting; the waiter keeps waiting and
  // its ledger entry stays so the real reply can still claim it.
  offers.push({ token: 'u2', abandoned: true })
  offers.push({ token: 'u3', abandoned: false })
  const waiter = { kind: 'offer', request: 'u3' }
  assert.equal(claimUploadOfferReply(offers, waiter, undefined), 'stale')
  assert.deepEqual(offers, [{ token: 'u3', abandoned: false }])
  assert.equal(claimUploadOfferReply(offers, waiter, undefined), 'active')
  assert.equal(offers.length, 0)

  // Tagged replies from a newer host remove only their own entry, and a
  // foreign flow's token leaves our ledger untouched.
  offers.push({ token: 'u4', abandoned: false })
  assert.equal(claimUploadOfferReply(offers, { kind: 'offer', request: 'u4' }, 'u4'), 'active')
  assert.equal(offers.length, 0)
  offers.push({ token: 'u5', abandoned: true })
  claimUploadOfferReply(offers, { kind: 'offer', request: 'u5' }, 'chat-abc-1')
  assert.deepEqual(offers, [{ token: 'u5', abandoned: true }])
  // A late tagged reply for our abandoned attempt still releases its entry.
  consumeStaleUploadOfferReply(offers, 'u5')
  assert.equal(offers.length, 0)
})

test('offers from a dead session cannot poison the FIFO ledger after reconnect', () => {
  // A cancelled/timed-out offer on the old socket stays in the ledger as
  // abandoned. After reconnect the host restarts upload ids and will never
  // answer that offer, so a new session's untagged accept must not pop it and
  // cancel the current upload's slot.
  const offers = [
    { token: 'u1', abandoned: true, epoch: 1 },
    { token: 'u2', abandoned: false, epoch: 2 },
  ]
  pruneUploadOffersForEpoch(offers, 2)
  assert.deepEqual(offers, [{ token: 'u2', abandoned: false, epoch: 2 }])
  const waiter = { kind: 'offer', request: 'u2' }
  assert.equal(claimUploadOfferReply(offers, waiter, undefined), 'active')
  assert.equal(offers.length, 0)

  // Entries without an epoch (test doubles / code before epochs existed) are
  // left alone; a null epoch is a no-op.
  const legacy = [{ token: 'u3', abandoned: true }]
  pruneUploadOffersForEpoch(legacy, 2)
  assert.equal(legacy.length, 1)
  pruneUploadOffersForEpoch(legacy, null)
  assert.equal(legacy.length, 1)
})

test('abandoned offers expire once their reply window passed', () => {
  // A cancelled offer may still be answered late by an old host (replies are
  // FIFO), so a recent abandoned entry must stay in order and an active entry
  // never expires.
  const offers = [
    { token: 'u1', abandoned: true, sentAt: 1000, epoch: 2 },
    { token: 'u2', abandoned: false, sentAt: 500, epoch: 2 },
  ]
  pruneStaleUploadOffers(offers, 29_999, 30_000)
  assert.deepEqual(offers, [
    { token: 'u1', abandoned: true, sentAt: 1000, epoch: 2 },
    { token: 'u2', abandoned: false, sentAt: 500, epoch: 2 },
  ])
  // Once the reply timeout has passed, the dead offer is retired while the
  // active one stays.
  pruneStaleUploadOffers(offers, 31_000, 30_000)
  assert.deepEqual(offers, [
    { token: 'u2', abandoned: false, sentAt: 500, epoch: 2 },
  ])
  // Entries without a timestamp (test doubles / older entries) keep the
  // historical FIFO behaviour, and bogus bounds are a no-op.
  const legacy = [{ token: 'u3', abandoned: true }]
  pruneStaleUploadOffers(legacy, 100_000, 30_000)
  assert.deepEqual(legacy, [{ token: 'u3', abandoned: true }])
  pruneStaleUploadOffers(legacy, Number.NaN, 30_000)
  pruneStaleUploadOffers(legacy, 100_000, -1)
  assert.equal(legacy.length, 1)
})

test('untagged replies with no outstanding offer never claim the waiter', () => {
  // A stray untagged reply from another flow sharing the file channel cannot
  // be proven to belong to this offer when the ledger has no entry for it.
  assert.equal(
    claimUploadOfferReply([], { kind: 'offer', request: 'u9' }, undefined),
    'none',
  )
  assert.equal(
    claimUploadOfferReply([], { kind: 'offer', request: 'u9' }, ''),
    'none',
  )
  assert.equal(
    claimUploadOfferReply([], { kind: 'offer', request: 'u9' }, null),
    'none',
  )
  // A tagged reply for our own token is still accepted.
  assert.equal(
    claimUploadOfferReply([], { kind: 'offer', request: 'u9' }, 'u9'),
    'active',
  )
})

test('old-host stale re-offers do not exhaust the ordinary retry budget', () => {
  assert.equal(uploadAttemptLimit, 5)
  assert.equal(uploadRetryLimitReached(1, 0), false)
  assert.equal(uploadRetryLimitReached(uploadAttemptLimit, 0), false)
  assert.equal(uploadRetryLimitReached(uploadAttemptLimit + 1, 0), true)
  // Several cancelled offers may sit ahead of the current one in an old
  // host's untagged FIFO; recovering from each must not fail the upload.
  assert.equal(uploadRetryLimitReached(1, 12), false)
  assert.equal(
    uploadRetryLimitReached(1, uploadStaleRetryLimit),
    false,
  )
  assert.equal(
    uploadRetryLimitReached(1, uploadStaleRetryLimit + 1),
    true,
  )
  // The stale budget never relaxes the ordinary attempt limit.
  assert.equal(uploadRetryLimitReached(uploadAttemptLimit + 1, 1), true)
})

test('late untagged accepts for superseded offers are cancelled once and expire', () => {
  const state = { pending: 0, expiresAt: 0 }
  assert.equal(consumeSupersededUntaggedOffer(state, 1000), false)

  noteSupersededUntaggedOffer(state, 1000, 30_000)
  noteSupersededUntaggedOffer(state, 1000, 30_000)
  assert.equal(consumeSupersededUntaggedOffer(state, 2000), true)
  assert.equal(consumeSupersededUntaggedOffer(state, 2000), true)
  assert.equal(consumeSupersededUntaggedOffer(state, 2000), false)

  // A single superseded offer can only justify one late cancel.
  noteSupersededUntaggedOffer(state, 5000, 30_000)
  assert.equal(consumeSupersededUntaggedOffer(state, 6000), true)
  assert.equal(consumeSupersededUntaggedOffer(state, 6000), false)

  // Past the reply window a stray accept belongs to someone else and is not
  // cancelled.
  noteSupersededUntaggedOffer(state, 7000, 30_000)
  assert.equal(consumeSupersededUntaggedOffer(state, 40_000), false)
  assert.equal(state.pending, 0)

  // Invalid clocks cannot create an immortal debt.
  noteSupersededUntaggedOffer(state, Number.NaN, 30_000)
  assert.equal(state.pending, 0)
  assert.equal(consumeSupersededUntaggedOffer(state, Number.NaN), false)
})

test('file sorting keeps directories first and uses natural names', () => {
  const entries = [
    { name: 'file10.txt', dir: false, size: 1, mtime: 10 },
    { name: 'File2.txt', dir: false, size: 2, mtime: 20 },
    { name: 'zeta-dir', dir: true, size: 0, mtime: 5 },
    { name: 'Alpha-dir', dir: true, size: 0, mtime: 50 },
  ]
  const asc = sortFileEntries(entries, { key: 'name', direction: 'asc' })
  assert.deepEqual(
    asc.map((entry) => [entry.name, entry.dir]),
    [
      ['Alpha-dir', true],
      ['zeta-dir', true],
      ['File2.txt', false],
      ['file10.txt', false],
    ],
  )
  const desc = sortFileEntries(entries, { key: 'name', direction: 'desc' })
  assert.deepEqual(
    desc.map((entry) => entry.name),
    ['zeta-dir', 'Alpha-dir', 'file10.txt', 'File2.txt'],
  )
})

test('file sorting orders sizes ascending and descending with directories first', () => {
  const entries = [
    { name: 'big.bin', dir: false, size: 300, mtime: 1 },
    { name: 'small.bin', dir: false, size: 10, mtime: 3 },
    { name: 'mid.bin', dir: false, size: 100, mtime: 2 },
    { name: 'dir-b', dir: true, size: 0, mtime: 1 },
    { name: 'dir-a', dir: true, size: 0, mtime: 9 },
  ]
  const asc = sortFileEntries(entries, { key: 'size', direction: 'asc' })
  assert.deepEqual(
    asc.map((entry) => entry.name),
    ['dir-a', 'dir-b', 'small.bin', 'mid.bin', 'big.bin'],
  )
  assert.equal(asc[0].dir, true)
  const desc = sortFileEntries(entries, { key: 'size', direction: 'desc' })
  assert.deepEqual(
    desc.map((entry) => entry.name),
    ['dir-a', 'dir-b', 'big.bin', 'mid.bin', 'small.bin'],
  )
  assert.equal(desc[0].dir, true)
})

test('file sorting orders mtime ascending and descending with directories first', () => {
  const entries = [
    { name: 'old.txt', dir: false, size: 1, mtime: 100 },
    { name: 'new.txt', dir: false, size: 1, mtime: 300 },
    { name: 'mid.txt', dir: false, size: 1, mtime: 200 },
    { name: 'folder', dir: true, size: 0, mtime: 999 },
  ]
  const asc = sortFileEntries(entries, { key: 'mtime', direction: 'asc' })
  assert.deepEqual(
    asc.map((entry) => entry.name),
    ['folder', 'old.txt', 'mid.txt', 'new.txt'],
  )
  const desc = sortFileEntries(entries, { key: 'mtime', direction: 'desc' })
  assert.deepEqual(
    desc.map((entry) => entry.name),
    ['folder', 'new.txt', 'mid.txt', 'old.txt'],
  )
})

test('file sorting falls back to name for tied values', () => {
  const entries = [
    { name: 'c.txt', dir: false, size: 10, mtime: 50 },
    { name: 'a.txt', dir: false, size: 10, mtime: 50 },
    { name: 'B.txt', dir: false, size: 10, mtime: 50 },
  ]
  for (const direction of ['asc', 'desc']) {
    for (const key of ['size', 'mtime']) {
      assert.deepEqual(
        sortFileEntries(entries, { key, direction }).map((e) => e.name),
        ['a.txt', 'B.txt', 'c.txt'],
      )
    }
  }
})

test('file sorting handles an empty list', () => {
  assert.deepEqual(sortFileEntries([], { key: 'name', direction: 'asc' }), [])
  assert.deepEqual(sortFileEntries([], { key: 'size', direction: 'desc' }), [])
  assert.deepEqual(sortFileEntries([], { key: 'mtime', direction: 'asc' }), [])
})

test('clicking a sort header toggles direction and switches columns ascending', () => {
  assert.deepEqual(
    toggleFileSort({ key: 'name', direction: 'asc' }, 'name'),
    { key: 'name', direction: 'desc' },
  )
  assert.deepEqual(
    toggleFileSort({ key: 'name', direction: 'desc' }, 'name'),
    { key: 'name', direction: 'asc' },
  )
  assert.deepEqual(
    toggleFileSort({ key: 'size', direction: 'desc' }, 'mtime'),
    { key: 'mtime', direction: 'asc' },
  )
})

test('sort choice is remembered per pane and invalid values fall back', () => {
  const map = new Map()
  const store = {
    getItem: (key) => map.get(key) ?? null,
    setItem: (key, value) => map.set(key, value),
  }
  assert.deepEqual(loadFileSort(store, 'remote'), {
    key: 'name',
    direction: 'asc',
  })
  saveFileSort(store, 'remote', { key: 'size', direction: 'desc' })
  saveFileSort(store, 'local', { key: 'mtime', direction: 'asc' })
  assert.deepEqual(loadFileSort(store, 'remote'), {
    key: 'size',
    direction: 'desc',
  })
  assert.deepEqual(loadFileSort(store, 'local'), {
    key: 'mtime',
    direction: 'asc',
  })
  assert.equal(map.get('molink.files.sort.remote'), 'size:desc')
  assert.deepEqual(parseFileSort('bogus'), { key: 'name', direction: 'asc' })
  assert.deepEqual(parseFileSort('size:sideways'), {
    key: 'name',
    direction: 'asc',
  })
  assert.deepEqual(parseFileSort(null), { key: 'name', direction: 'asc' })
})
