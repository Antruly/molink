// Unit tests for the terminal's system font resolution and palette wiring.
//
// The Linux shell hands GNOME's `monospace-font-name` to the page as
// `termFont`; these tests pin the parsing, platform fallbacks and that both
// themes carry the whole 16-colour ANSI palette.
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  DEFAULT_TERMINAL_FONT_SIZE,
  TERMINAL_DARK_THEME,
  TERMINAL_LIGHT_THEME,
  detectTerminalPlatform,
  parseMonospaceFont,
  resolveTerminalFont,
  systemFontFromSearch,
} from './terminal-font.ts'

test('GNOME monospace font name splits into family and size', () => {
  assert.deepEqual(parseMonospaceFont('Ubuntu Mono 13'), {
    family: 'Ubuntu Mono',
    size: 13,
  })
  assert.deepEqual(parseMonospaceFont('DejaVu Sans Mono 11'), {
    family: 'DejaVu Sans Mono',
    size: 11,
  })
  assert.deepEqual(parseMonospaceFont("'JetBrains Mono 12'"), {
    family: 'JetBrains Mono',
    size: 12,
  })
  assert.deepEqual(parseMonospaceFont('Monospace'), {
    family: 'Monospace',
    size: DEFAULT_TERMINAL_FONT_SIZE,
  })
  assert.equal(parseMonospaceFont('   '), null)
})

test('system font from URL is preferred over the Linux fallback stack', () => {
  const spec = systemFontFromSearch('?host=127.0.0.1&termFont=Ubuntu%20Mono%2013')
  assert.equal(spec, 'Ubuntu Mono 13')
  const resolved = resolveTerminalFont(spec, 'linux')
  assert.equal(resolved.fontSize, 13)
  assert.ok(resolved.fontFamily.startsWith('"Ubuntu Mono", '))
  assert.ok(resolved.fontFamily.includes('ui-monospace'))
})

test('platform fallbacks match the desktop conventions', () => {
  const windows = resolveTerminalFont('', 'windows')
  assert.equal(windows.fontSize, DEFAULT_TERMINAL_FONT_SIZE)
  assert.ok(windows.fontFamily.includes('"Cascadia Mono"'))
  assert.ok(windows.fontFamily.includes('Consolas'))

  const macos = resolveTerminalFont('', 'macos')
  assert.ok(macos.fontFamily.includes('"SF Mono"'))
  assert.ok(macos.fontFamily.includes('Menlo'))

  const linux = resolveTerminalFont('', 'linux')
  assert.ok(linux.fontFamily.startsWith('ui-monospace'))
})

test('platform detection uses the shell parameter first, then the UA', () => {
  assert.equal(detectTerminalPlatform('macos', 'Win32', 'Windows'), 'macos')
  assert.equal(
    detectTerminalPlatform('web', 'MacIntel', 'Mozilla/5.0 (Macintosh)'),
    'macos',
  )
  assert.equal(
    detectTerminalPlatform('web', 'Win32', 'Mozilla/5.0 (Windows NT 10.0)'),
    'windows',
  )
  assert.equal(
    detectTerminalPlatform('web', 'Linux x86_64', 'Mozilla/5.0 (X11)'),
    'linux',
  )
})

test('dark and light themes carry the full ANSI palette', () => {
  const ansi = [
    'black',
    'red',
    'green',
    'yellow',
    'blue',
    'magenta',
    'cyan',
    'white',
    'brightBlack',
    'brightRed',
    'brightGreen',
    'brightYellow',
    'brightBlue',
    'brightMagenta',
    'brightCyan',
    'brightWhite',
  ]
  for (const theme of [TERMINAL_DARK_THEME, TERMINAL_LIGHT_THEME]) {
    for (const key of ansi) {
      assert.match(theme[key], /^#[0-9a-f]{6}$/)
    }
    assert.match(theme.background, /^#[0-9a-f]{6}$/)
    assert.match(theme.foreground, /^#[0-9a-f]{6}$/)
    assert.match(theme.cursor, /^#[0-9a-f]{6}$/)
    assert.match(theme.selectionBackground, /^#[0-9a-f]{6}$/)
  }
  assert.notEqual(TERMINAL_DARK_THEME.background, TERMINAL_LIGHT_THEME.background)
})
