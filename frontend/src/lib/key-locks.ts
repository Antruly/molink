/// CapsLock/NumLock state of the keyboard the viewer is typing on.
///
/// A remote session has two keyboards and one of them is invisible to the
/// other side: the viewer sends key codes, so the host's own lock keys decide
/// whether `KeyA` types `A` and whether `Numpad1` is a digit or End. Reporting
/// the viewer's state with the key event lets the host adopt it instead of
/// guessing.
///
/// `getModifierState` is the only portable way to read a lock key, and a few
/// embedded browsers return false for everything. A state that cannot be read
/// is reported as null: the host then keeps its previous behaviour rather than
/// being told the viewer has both lock keys off.
export interface KeyboardLocks {
  caps: boolean
  num: boolean
}

type ModifierSource = {
  getModifierState?: (key: string) => boolean
  /// `false` marks an event the page built with `new KeyboardEvent()`. Only
  /// missing on browsers too old to expose it, and those are treated as real.
  isTrusted?: boolean
} | null | undefined

export function readKeyboardLocks(event: ModifierSource): KeyboardLocks | null {
  if (!event || typeof event.getModifierState !== 'function') return null
  // A script-made event answers with the flags it was constructed with
  // (`modifierCapsLock` defaults to false), not with the state of the keyboard
  // in front of the user. Reporting that would tell the host both lock keys are
  // off and flip them; the Android key strip builds its keys exactly this way,
  // so its first press would clear the host's CapsLock.
  if (event.isTrusted === false) return null
  try {
    return {
      caps: event.getModifierState('CapsLock'),
      num: event.getModifierState('NumLock'),
    }
  } catch {
    // A hostile or partial implementation must not break key forwarding.
    return null
  }
}

/// True when this key is the first one after a lock change, so the host has to
/// be told again. Sending it on every key would put two booleans on the wire
/// for each keystroke; the host only needs the change.
export function locksChanged(
  previous: KeyboardLocks | null,
  next: KeyboardLocks | null,
): boolean {
  if (!next) return false
  if (!previous) return true
  return previous.caps !== next.caps || previous.num !== next.num
}
