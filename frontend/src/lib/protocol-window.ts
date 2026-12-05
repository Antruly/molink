/// The protocol window a host states before it asks for credentials.
///
/// `hello_required` carries `protocol_min` / `protocol_max`: the wire versions
/// the host can serve. Reading it here (instead of after a rejected hello)
/// lets the page stop before the user spends a verification code on a session
/// that cannot start. The fields are optional: a host from before the window
/// existed says nothing, which must stay compatible.

export interface ProtocolWindowVerdict {
  /// True when the host stated at least one usable bound.
  stated: boolean
  /// Lowest version the host serves; `-Infinity` when it stated no minimum.
  min: number
  /// Highest version the host serves; `Infinity` when it stated no maximum.
  max: number
  /// Whether `clientVersion` falls inside the stated window.
  compatible: boolean
}

/// Reads one optional integer bound. Anything that is not a finite number
/// greater than zero is ignored, like any other unreadable field: a broken
/// advertisement must not lock out a session that would otherwise run.
function readBound(value: unknown): number | null {
  if (typeof value !== 'number' || !Number.isFinite(value) || value <= 0) {
    return null
  }
  return value
}

/// Decides whether a viewer speaking `clientVersion` is inside the window the
/// host announced in `hello_required`.
export function readProtocolWindow(
  source: unknown,
  clientVersion: number,
): ProtocolWindowVerdict {
  const message =
    typeof source === 'object' && source !== null
      ? (source as Record<string, unknown>)
      : {}
  const rawMin = readBound(message.protocol_min)
  const rawMax = readBound(message.protocol_max)
  // A host that states min > max is telling us nothing usable; fall back to
  // "no statement" and let the host's own hello gate decide.
  const inverted = rawMin !== null && rawMax !== null && rawMin > rawMax
  const min = rawMin !== null && !inverted ? rawMin : -Infinity
  const max = rawMax !== null && !inverted ? rawMax : Infinity
  const stated = min !== -Infinity || max !== Infinity
  return {
    stated,
    min,
    max,
    compatible: clientVersion >= min && clientVersion <= max,
  }
}
