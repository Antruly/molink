/// A machine-readable view of the last failed `POST /api/settings`, so the
/// settings panel can explain *which* control was refused instead of only
/// saying "save failed".
///
/// The core answers `invalid_ip_allowlist` with the 1-based position of the
/// offending token (`entry`), which is the only failure a user can fix by
/// editing the field they just typed into. Everything else keeps the generic
/// note.
export interface SettingsFailure {
  code: string
  /// 1-based index of the rejected allowlist token, 0 when the failure is not
  /// entry-specific.
  entry: number
}

/// A safe view of a thrown settings error: only the stable code and the entry
/// index, never a raw server string, so the panel cannot render unescaped host
/// text into the page.
export function settingsFailureFrom(error: unknown): SettingsFailure | null {
  if (typeof error !== 'object' || error === null) return null
  const code = (error as { code?: unknown }).code
  if (typeof code !== 'string' || code === '') return null
  const raw = (error as { entry?: unknown }).entry
  const entry =
    typeof raw === 'number' && Number.isInteger(raw) && raw > 0 ? raw : 0
  return { code, entry }
}

/// The translation key that explains `failure` next to the field that caused
/// it, or null when the panel only has the generic note.
export function settingsFailureNoteKey(
  failure: SettingsFailure | null,
): string | null {
  if (failure === null) return null
  if (failure.code === 'invalid_ip_allowlist') {
    return 'settings.ipAllowlistInvalid'
  }
  return null
}
