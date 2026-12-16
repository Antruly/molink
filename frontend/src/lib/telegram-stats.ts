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
