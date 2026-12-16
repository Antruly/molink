// Input-injection backend as the stats card reads it off `/api/stats`.
//
// The host already names the backend on `/healthz` (`services.input`) and
// `/api/info` (`input.backend`). The stats panel gets the same block on its own
// poll so "which backend injects my clicks" has an answer beside the capture
// backend without opening another endpoint. `available: false` means the
// backend exists but cannot reach the desktop (for example a macOS host
// without the Accessibility grant), and `note` carries the host's reason.
//
// An absent block means the core predates this field; return null and the card
// hides the row rather than printing an empty backend name.

export interface HostInputStats {
  available?: boolean
  backend?: string
  note?: string
}

export interface InputVerdict {
  /// The backend can actually inject into the desktop right now.
  available: boolean
  /// Backend name, e.g. "x11-xtest", "wayland-portal", "sendinput".
  backend: string
  /// Host's own reason when the backend cannot inject; empty otherwise.
  note: string
}

/// What the home page's input chip should say on hover, from the `input`
/// block `/api/device` carries: the backend that injects clicks and keys, or
/// why it cannot reach the desktop. Null when the core does not report the
/// block, or reports nothing worth printing (an available host without a
/// backend name, an unavailable host without a note) — the chip then stays a
/// plain label instead of an empty tooltip.
export function inputChipHint(
  input: HostInputStats | null | undefined,
): { kind: 'backend' | 'note'; value: string } | null {
  if (!input) return null
  const backend = typeof input.backend === 'string' ? input.backend.trim() : ''
  const note = typeof input.note === 'string' ? input.note.trim() : ''
  if (input.available === true) {
    // "none" is the host's placeholder for a missing backend, never a name.
    return backend === '' || backend === 'none'
      ? null
      : { kind: 'backend', value: backend }
  }
  return note === '' ? null : { kind: 'note', value: note }
}

export function inputVerdict(
  input: HostInputStats | null | undefined,
): InputVerdict | null {
  if (!input) return null
  const backend = typeof input.backend === 'string' ? input.backend.trim() : ''
  const note = typeof input.note === 'string' ? input.note.trim() : ''
  return { available: input.available === true, backend, note }
}
