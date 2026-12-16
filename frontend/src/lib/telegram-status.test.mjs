import test from 'node:test'
import assert from 'node:assert/strict'

import { telegramNavStatus } from './telegram-status.ts'

test('telegramNavStatus stays muted until a bind payload arrives', () => {
  assert.deepEqual(telegramNavStatus(undefined), {
    state: 'unknown',
    tone: 'bg-muted/40',
    hintKey: 'telegram.loading',
    chatId: '',
  })
  assert.deepEqual(telegramNavStatus(null), {
    state: 'unknown',
    tone: 'bg-muted/40',
    hintKey: 'telegram.loading',
    chatId: '',
  })
  assert.equal(telegramNavStatus(null, 'telegram.error').hintKey, 'telegram.error')
  assert.equal(
    telegramNavStatus(null, 'telegram.unsupported').hintKey,
    'telegram.unsupported',
  )
})

test('telegramNavStatus reports disabled with a grey dot', () => {
  assert.deepEqual(
    telegramNavStatus({ enabled: false, bound: false, chat_id: '', code: '' }),
    {
      state: 'disabled',
      tone: 'bg-muted/60',
      hintKey: 'telegram.disabled',
      chatId: '',
    },
  )
})

test('telegramNavStatus reports waiting binding with an amber dot', () => {
  assert.deepEqual(
    telegramNavStatus({
      enabled: true,
      bound: false,
      chat_id: '',
      code: '123456',
    }),
    {
      state: 'waiting',
      tone: 'bg-amber-500',
      hintKey: 'telegram.waiting',
      chatId: '',
    },
  )
})

test('telegramNavStatus reports bound with a green dot and the chat id', () => {
  assert.deepEqual(
    telegramNavStatus({
      enabled: true,
      bound: true,
      chat_id: '424242',
      code: '',
    }),
    {
      state: 'bound',
      tone: 'bg-emerald-500',
      hintKey: 'telegram.chat',
      chatId: '424242',
    },
  )
})

test('telegramNavStatus trims the chat id and falls back to the bound hint', () => {
  const trimmed = telegramNavStatus({
    enabled: true,
    bound: true,
    chat_id: '  424242  ',
    code: '',
  })
  assert.equal(trimmed.chatId, '424242')
  assert.equal(trimmed.hintKey, 'telegram.chat')

  const blank = telegramNavStatus({
    enabled: true,
    bound: true,
    chat_id: '   ',
    code: '',
  })
  assert.equal(blank.state, 'bound')
  assert.equal(blank.chatId, '')
  assert.equal(blank.hintKey, 'telegram.bound')
})
