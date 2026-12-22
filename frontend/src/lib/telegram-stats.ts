// Telegram event subscriptions as `/api/stats.telegram` reports them.
//
// The startup line already prints `(events: ...)`, but the settings page can
// only be reached from the local machine and the log rotates; the stats card
// reads the same subscriptions off its existing poll so "why did the port
// conflict not reach my phone" has an answer without reading the log. A field
// the core omits counts as not subscribed — an older core cannot have
// enabled a subscription it did not know about.

export interface TelegramSubscriptionState {
  access_requests?: boolean
  session_events?: boolean
  alerts?: boolean
}

export type TelegramEvent = 'access_request' | 'session_event' | 'alert'

/// Subscribed event names in the same order the start-up line prints them.
export function telegramEvents(
  telegram: TelegramSubscriptionState | null | undefined,
): TelegramEvent[] {
  if (!telegram) return []
  const events: TelegramEvent[] = []
  if (telegram.access_requests === true) events.push('access_request')
  if (telegram.session_events === true) events.push('session_event')
  if (telegram.alerts === true) events.push('alert')
  return events
}

export interface TelegramEventCounters {
  events_sent?: number
  events_failed?: number
  events_dropped?: number
}

export interface TelegramEventDelivery {
  sent: number
  failed: number
  dropped: number
}

/// Session-event delivery totals behind the panel's Telegram row. The value
/// line counts access-request sends, so `failed` stays at zero while the
/// session events path (which sends once and never retries) silently drops
/// messages; this reads the same counters the `telegram.event` log lines use.
/// Returns null for a core old enough to omit all three fields: "this core
/// cannot say" is not "zero dropped".
export function telegramEventDelivery(
  telegram: TelegramEventCounters | null | undefined,
): TelegramEventDelivery | null {
  if (!telegram) return null
  if (
    telegram.events_sent === undefined &&
    telegram.events_failed === undefined &&
    telegram.events_dropped === undefined
  ) {
    return null
  }
  const count = (value: number | undefined) =>
    typeof value === 'number' && Number.isFinite(value) && value > 0
      ? Math.floor(value)
      : 0
  return {
    sent: count(telegram.events_sent),
    failed: count(telegram.events_failed),
    dropped: count(telegram.events_dropped),
  }
}

export interface TelegramApprovalCounters {
  commands?: number
  approved?: number
  denied?: number
  ignored?: number
  callbacks_stale?: number
}

export interface TelegramApprovalCounts {
  commands: number
  approved: number
  denied: number
  ignored: number
  stale: number
}

/// `/approve` and `/deny` usage behind the stats card's Telegram approval
/// row: commands typed in the chat, the ones that acted on a pending request,
/// messages ignored from other chats, and button presses that arrived after
/// the request was already handled or expired. Returns null for a core old
/// enough to omit all five fields: "this core cannot say" is not "zero".
export function telegramApprovalCounts(
  telegram: TelegramApprovalCounters | null | undefined,
): TelegramApprovalCounts | null {
  if (!telegram) return null
  if (
    telegram.commands === undefined &&
    telegram.approved === undefined &&
    telegram.denied === undefined &&
    telegram.ignored === undefined &&
    telegram.callbacks_stale === undefined
  ) {
    return null
  }
  const count = (value: number | undefined) =>
    typeof value === 'number' && Number.isFinite(value) && value > 0
      ? Math.floor(value)
      : 0
  return {
    commands: count(telegram.commands),
    approved: count(telegram.approved),
    denied: count(telegram.denied),
    ignored: count(telegram.ignored),
    stale: count(telegram.callbacks_stale),
  }
}

export interface TelegramBindingState {
  bound?: boolean
  binding?: boolean
}

export type TelegramBindPhase = 'bound' | 'binding' | 'unknown'

/// Whether the stats poll sees a bound chat, the one-time bind wait, or a
/// core that predates `bound`/`binding`. While binding the sent/failed totals
/// stay at zero because nothing has a destination yet; the stats card says
/// "waiting for bind" instead of a misleading 0 sent / 0 failed.
export function telegramBindPhase(
  telegram: TelegramBindingState | null | undefined,
): TelegramBindPhase {
  if (!telegram) return 'unknown'
  if (telegram.bound === true) return 'bound'
  if (telegram.binding === true) return 'binding'
  return 'unknown'
}

/// Locale key for one event name so every caller labels it the same way.
export function telegramEventLabelKey(event: TelegramEvent): string {
  switch (event) {
    case 'access_request':
      return 'stats.telegramEventAccess'
    case 'session_event':
      return 'stats.telegramEventSession'
    case 'alert':
      return 'stats.telegramEventAlert'
  }
}
