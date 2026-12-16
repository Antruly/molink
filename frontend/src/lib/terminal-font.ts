/// Appearance for the remote terminal: the host desktop's monospace font and
/// the light/dark xterm palettes.
///
/// xterm.js exposes the light/dark switch only through `theme`, so both ANSI
/// palettes are spelled out here (matching uvscope's terminal view) and the
/// panel swaps the whole object when the app skin changes.

import type { ITheme } from '@xterm/xterm'

export const TERMINAL_DARK_THEME: ITheme = {
  background: '#0b1018',
  foreground: '#d7e0ea',
  cursor: '#4be3c2',
  cursorAccent: '#0b1018',
  selectionBackground: '#294357',
  black: '#141b25',
  red: '#ff6b81',
  green: '#5ee2a0',
  yellow: '#f0c674',
  blue: '#7c9cff',
  magenta: '#d18aff',
  cyan: '#4be3c2',
  white: '#d7e0ea',
  brightBlack: '#64748b',
  brightRed: '#ff8a9b',
  brightGreen: '#82f0bb',
  brightYellow: '#ffd98e',
  brightBlue: '#a3b8ff',
  brightMagenta: '#e3b3ff',
  brightCyan: '#8af5df',
  brightWhite: '#ffffff',
  scrollbarSliderBackground: 'rgba(215, 224, 234, 0.18)',
  scrollbarSliderHoverBackground: 'rgba(215, 224, 234, 0.34)',
  scrollbarSliderActiveBackground: 'rgba(75, 227, 194, 0.5)',
}

export const TERMINAL_LIGHT_THEME: ITheme = {
  background: '#fbfcfe',
  foreground: '#1f2937',
  cursor: '#0f766e',
  cursorAccent: '#fbfcfe',
  selectionBackground: '#c7d7ea',
  black: '#334155',
  red: '#b42318',
  green: '#047857',
  yellow: '#a16207',
  blue: '#1d4ed8',
  magenta: '#7e22ce',
  cyan: '#0f766e',
  white: '#475569',
  brightBlack: '#64748b',
  brightRed: '#dc2626',
  brightGreen: '#059669',
  brightYellow: '#ca8a04',
  brightBlue: '#2563eb',
  brightMagenta: '#9333ea',
  brightCyan: '#0d9488',
  brightWhite: '#0f172a',
  scrollbarSliderBackground: 'rgba(31, 41, 55, 0.18)',
  scrollbarSliderHoverBackground: 'rgba(31, 41, 55, 0.34)',
  scrollbarSliderActiveBackground: 'rgba(15, 118, 110, 0.5)',
}

export type TerminalPlatform = 'linux' | 'windows' | 'macos' | 'web'

export const DEFAULT_TERMINAL_FONT_SIZE = 13

/// Fallbacks per desktop. Windows users expect Consolas/Cascadia, macOS
/// SF Mono/Menlo, and Linux falls back to the browser's system monospace when
/// the shell could not read GNOME's preference.
const FALLBACK_STACKS: Record<TerminalPlatform, string> = {
  linux:
    'ui-monospace, SFMono-Regular, "Ubuntu Mono", "DejaVu Sans Mono", "Noto Sans Mono", "Liberation Mono", monospace',
  windows:
    '"Cascadia Mono", Consolas, ui-monospace, "Courier New", monospace',
  macos: '"SF Mono", Menlo, Monaco, ui-monospace, monospace',
  web:
    'ui-monospace, SFMono-Regular, "Ubuntu Mono", "DejaVu Sans Mono", "Noto Sans Mono", "Liberation Mono", monospace',
}

export interface TerminalFontResolution {
  fontFamily: string
  fontSize: number
  /// The raw system specification (e.g. "Ubuntu Mono 13"), empty on fallback.
  systemFont: string
}

/// Pull the shell-provided font from the page query string. The Linux shell
/// reads `org.gnome.desktop.interface monospace-font-name` once at startup and
/// appends it as `termFont`.
export function systemFontFromSearch(search: string): string {
  const params = new URLSearchParams(search)
  const value = params.get('termFont') ?? params.get('monospace_font') ?? ''
  return value.trim()
}

/// Which platform's font defaults apply. A native shell passes `platform` in
/// the URL; in a plain browser infer from the user agent.
export function detectTerminalPlatform(
  platform: string | undefined,
  navigatorPlatform = '',
  userAgent = '',
): TerminalPlatform {
  if (
    platform === 'linux' ||
    platform === 'windows' ||
    platform === 'macos'
  ) {
    return platform
  }
  const probe = `${navigatorPlatform} ${userAgent}`
  if (/mac/i.test(probe)) return 'macos'
  if (/win/i.test(probe)) return 'windows'
  return 'linux'
}

/// Parse "Ubuntu Mono 13" / "DejaVu Sans Mono 11" into family and size.
/// GSettings' font syntax puts the size last; names without one keep the
/// default 13px.
export function parseMonospaceFont(spec: string): {
  family: string
  size: number
} | null {
  let raw = spec.trim()
  if (raw === '') return null
  if (
    raw.length >= 2 &&
    ((raw.startsWith("'") && raw.endsWith("'")) ||
      (raw.startsWith('"') && raw.endsWith('"')))
  ) {
    raw = raw.slice(1, -1).trim()
  }
  if (raw === '') return null
  let family = raw
  let size = DEFAULT_TERMINAL_FONT_SIZE
  const match = raw.match(/^(.*\S)\s+(\d+(?:\.\d+)?)$/)
  if (match !== null) {
    family = match[1].trim()
    const parsed = Number(match[2])
    if (Number.isFinite(parsed) && parsed > 0) {
      size = Math.min(72, Math.max(6, Math.round(parsed)))
    }
  }
  if (family === '') return null
  return { family, size }
}

function quoteFontFamily(family: string): string {
  const escaped = family.replace(/\\/g, '\\\\').replace(/"/g, '\\"')
  return `"${escaped}"`
}

export function resolveTerminalFont(
  systemFontSpec: string,
  platform: TerminalPlatform,
): TerminalFontResolution {
  const fallback = FALLBACK_STACKS[platform]
  const parsed = parseMonospaceFont(systemFontSpec)
  if (parsed === null) {
    return {
      fontFamily: fallback,
      fontSize: DEFAULT_TERMINAL_FONT_SIZE,
      systemFont: '',
    }
  }
  return {
    fontFamily: `${quoteFontFamily(parsed.family)}, ${fallback}`,
    fontSize: parsed.size,
    systemFont: systemFontSpec.trim(),
  }
}
