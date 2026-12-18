/// Host audio loopback profiles, shared by the settings page and its tests.
///
/// `POST /api/settings?audio_quality=...` accepts exactly these three values and
/// an older core may omit the field from `GET /api/settings`, which means the
/// default profile `balanced`.
export type AudioQuality = 'high' | 'balanced' | 'low'

export const AUDIO_QUALITY_OPTIONS: readonly {
  value: AudioQuality
  labelKey: string
}[] = [
  { value: 'high', labelKey: 'settings.audioQualityHigh' },
  { value: 'balanced', labelKey: 'settings.audioQualityBalanced' },
  { value: 'low', labelKey: 'settings.audioQualityLow' },
]

export function currentAudioQuality(
  settings: { audio_quality?: string } | null | undefined,
): AudioQuality {
  const value = settings?.audio_quality
  if (value === 'high' || value === 'balanced' || value === 'low') return value
  return 'balanced'
}
