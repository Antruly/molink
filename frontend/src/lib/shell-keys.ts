/// Receiver for the Android shell's on-screen key strip.
///
/// The native `MainActivity` toolbar calls `window.molinkKeys(modifiers, key)`
/// (see mobile/android ModifierKeys.kt). The handler turns that into the same
/// keydown/keyup sequence a physical keyboard would produce, so the existing
/// forwarding path in SessionView sends it to the host unchanged. Touch
/// handling is untouched.
///
/// Modifiers are pressed first and released last, in a fixed order, because
/// the forwarding path forwards every `KeyboardEvent.code` separately: a
/// synthetic `ctrlKey: true` on the main key alone would arrive at the host as
/// a bare "c". `win` is accepted as an alias for the JS `metaKey`.

import { keyToCode } from './key-code.ts'

export type ShellModifier = 'ctrl' | 'alt' | 'shift' | 'meta'

export interface ShellKeyStroke {
  type: 'keydown' | 'keyup'
  key: string
  code: string
  ctrlKey: boolean
  altKey: boolean
  shiftKey: boolean
  metaKey: boolean
}

const MODIFIER_ORDER: readonly ShellModifier[] = ['ctrl', 'alt', 'shift', 'meta']

const MODIFIER_KEY: Record<ShellModifier, { key: string; code: string }> = {
  ctrl: { key: 'Control', code: 'ControlLeft' },
  alt: { key: 'Alt', code: 'AltLeft' },
  shift: { key: 'Shift', code: 'ShiftLeft' },
  meta: { key: 'Meta', code: 'MetaLeft' },
}

/// Toolbar labels (`Esc`, `↑`, …) and a few friendly aliases. Lowercase keys.
const NAMED_KEYS: Record<string, { key: string; code: string }> = {
  esc: { key: 'Escape', code: 'Escape' },
  escape: { key: 'Escape', code: 'Escape' },
  tab: { key: 'Tab', code: 'Tab' },
  enter: { key: 'Enter', code: 'Enter' },
  return: { key: 'Enter', code: 'Enter' },
  backspace: { key: 'Backspace', code: 'Backspace' },
  bksp: { key: 'Backspace', code: 'Backspace' },
  '⌫': { key: 'Backspace', code: 'Backspace' },
  del: { key: 'Delete', code: 'Delete' },
  delete: { key: 'Delete', code: 'Delete' },
  up: { key: 'ArrowUp', code: 'ArrowUp' },
  '↑': { key: 'ArrowUp', code: 'ArrowUp' },
  down: { key: 'ArrowDown', code: 'ArrowDown' },
  '↓': { key: 'ArrowDown', code: 'ArrowDown' },
  left: { key: 'ArrowLeft', code: 'ArrowLeft' },
  '←': { key: 'ArrowLeft', code: 'ArrowLeft' },
  right: { key: 'ArrowRight', code: 'ArrowRight' },
  '→': { key: 'ArrowRight', code: 'ArrowRight' },
}

/// Accepts the names the Kotlin toolbar sends plus the usual JS aliases.
export function normalizeShellModifiers(input: unknown): ShellModifier[] {
  if (!Array.isArray(input)) return []
  const selected = new Set<ShellModifier>()
  for (const item of input) {
    if (typeof item !== 'string') continue
    switch (item.trim().toLowerCase()) {
      case 'ctrl':
      case 'control':
        selected.add('ctrl')
        break
      case 'alt':
        selected.add('alt')
        break
      case 'shift':
        selected.add('shift')
        break
      case 'meta':
      case 'win':
      case 'super':
      case 'cmd':
      case 'command':
        selected.add('meta')
        break
      default:
        break
    }
  }
  return MODIFIER_ORDER.filter((modifier) => selected.has(modifier))
}

/// `key` + physical `code` for one toolbar key. Null means "not a key we know".
export function shellKeyDescriptor(
  rawKey: unknown,
  shift = false,
): { key: string; code: string } | null {
  if (typeof rawKey !== 'string') return null
  const value = rawKey.trim()
  if (value === '') return null
  const named = NAMED_KEYS[value.toLowerCase()]
  if (named !== undefined) return named
  if (value.length === 1) {
    const code = keyToCode(value)
    if (code === '') return null
    // A shifted letter reaches a real page as 'C', not 'c'. The host keys off
    // `code`, so this only matters to page-level listeners.
    const key = shift && value >= 'a' && value <= 'z' ? value.toUpperCase() : value
    return { key, code }
  }
  const code = keyToCode(value)
  if (code === '') return null
  return { key: value, code }
}

/// The complete press/release sequence for one toolbar tap.
///
/// Example, Ctrl+Shift+Esc:
///   ControlLeft down → ShiftLeft down → Escape down → Escape up →
///   ShiftLeft up → ControlLeft up
export function shellKeyPlan(modifiers: unknown, rawKey: unknown): ShellKeyStroke[] {
  const mods = normalizeShellModifiers(modifiers)
  const descriptor = shellKeyDescriptor(rawKey, mods.includes('shift'))
  if (descriptor === null) return []

  const flags = { ctrlKey: false, altKey: false, shiftKey: false, metaKey: false }
  const apply = (held: readonly ShellModifier[]) => {
    flags.ctrlKey = held.includes('ctrl')
    flags.altKey = held.includes('alt')
    flags.shiftKey = held.includes('shift')
    flags.metaKey = held.includes('meta')
  }

  const strokes: ShellKeyStroke[] = []
  const held: ShellModifier[] = []
  for (const modifier of mods) {
    held.push(modifier)
    apply(held)
    strokes.push({ type: 'keydown', ...MODIFIER_KEY[modifier], ...flags })
  }
  apply(mods)
  const main = { key: descriptor.key, code: descriptor.code, ...flags }
  strokes.push({ type: 'keydown', ...main })
  strokes.push({ type: 'keyup', ...main })
  for (let index = mods.length - 1; index >= 0; index -= 1) {
    const modifier = mods[index]
    held.pop()
    apply(held)
    strokes.push({ type: 'keyup', ...MODIFIER_KEY[modifier], ...flags })
  }
  return strokes
}

function toEvent(stroke: ShellKeyStroke): KeyboardEvent {
  return new KeyboardEvent(stroke.type, {
    key: stroke.key,
    code: stroke.code,
    ctrlKey: stroke.ctrlKey,
    altKey: stroke.altKey,
    shiftKey: stroke.shiftKey,
    metaKey: stroke.metaKey,
    bubbles: true,
    cancelable: true,
    composed: true,
  })
}

/// Dispatches the plan to the focused element, where the page's capture-phase
/// key forwarding sees it. Returns false for an unknown key or no target.
export function dispatchShellKey(
  modifiers: unknown,
  rawKey: unknown,
  doc: Document = document,
): boolean {
  const plan = shellKeyPlan(modifiers, rawKey)
  if (plan.length === 0) return false
  const target = doc.activeElement ?? doc.body ?? doc.documentElement
  if (target === null) return false
  for (const stroke of plan) target.dispatchEvent(toEvent(stroke))
  return true
}

/// Installs `window.molinkKeys` once. Safe in a plain browser (nothing calls
/// it) and idempotent across repeated document injection.
export function installShellKeys(target: Window = window): void {
  const holder = target as Window & {
    molinkKeys?: (modifiers: unknown, key: unknown) => boolean
  }
  if (typeof holder.molinkKeys === 'function') return
  holder.molinkKeys = (modifiers, key) => dispatchShellKey(modifiers, key, target.document)
}
