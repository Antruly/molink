import type { TelegramBind } from './api'

/// What the settings nav dot can say about the Telegram bind state. `unknown`
/// covers the first fetch, a failed fetch and a core without the bind endpoint;
/// the three real states mirror TelegramPanel's tone classes.
export type TelegramNavState = 'unknown' | 'disabled' | 'waiting' | 'bound'

export interface TelegramNavStatus {
  state: TelegramNavState
  /// Tailwind background class for the dot.
  tone: string
  /// Locale key for the hover title; the bound-with-chat-id case instead uses
  /// `telegram.chat` with `chatId`.
  hintKey: string
  chatId: string
}

/// Derive the nav dot from the loopback bind status. `fallbackHintKey` is used
/// when no bind payload is available (still loading, fetch failed, or the core
/// is too old to answer `/api/telegram/bind`).
export function telegramNavStatus(
  bind: TelegramBind | null | undefined,
  fallbackHintKey = 'telegram.loading',
): TelegramNavStatus {
  if (!bind) {
    return {
      state: 'unknown',
      tone: 'bg-muted/40',
      hintKey: fallbackHintKey,
      chatId: '',
    }
  }
  if (!bind.enabled) {
    return {
      state: 'disabled',
      tone: 'bg-muted/60',
      hintKey: 'telegram.disabled',
      chatId: '',
    }
  }
  if (!bind.bound) {
    return {
      state: 'waiting',
      tone: 'bg-amber-500',
      hintKey: 'telegram.waiting',
      chatId: '',
    }
  }
  const chatId = typeof bind.chat_id === 'string' ? bind.chat_id.trim() : ''
  return {
    state: 'bound',
    tone: 'bg-emerald-500',
    hintKey: chatId ? 'telegram.chat' : 'telegram.bound',
    chatId,
  }
}
