import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import { settingsSaveQuery } from '../src/lib/settings-query.ts'

const zh = JSON.parse(
  readFileSync(new URL('../src/locales/zh-CN.json', import.meta.url)),
)
const en = JSON.parse(
  readFileSync(new URL('../src/locales/en.json', import.meta.url)),
)

const base = {
  allowRemote: true,
  allowWeb: false,
  discovery: false,
  allowAccessRequests: true,
  name: '书房主机',
}

test('the certificate switch is absent until the user touches it', () => {
  const query = settingsSaveQuery(base)
  assert.equal(query.has('server_insecure_tls'), false)
  // The always-sent fields keep their existing names and encoding.
  assert.equal(query.get('allow_remote'), '1')
  assert.equal(query.get('allow_web'), '0')
  assert.equal(query.get('name'), '书房主机')
})

test('the certificate switch is sent as 1 or 0', () => {
  assert.equal(
    settingsSaveQuery({ ...base, serverInsecureTls: true }).get(
      'server_insecure_tls',
    ),
    '1',
  )
  assert.equal(
    settingsSaveQuery({ ...base, serverInsecureTls: false }).get(
      'server_insecure_tls',
    ),
    '0',
  )
})

test('turning the switch on does not disturb the other settings', () => {
  const query = settingsSaveQuery({
    ...base,
    encryptLan: true,
    portForwardEnabled: true,
    serverInsecureTls: true,
  })
  assert.equal(query.get('encrypt_lan'), '1')
  assert.equal(query.get('port_forward_enabled'), '1')
  assert.equal(query.get('allow_remote'), '1')
  assert.equal(query.get('allow_web'), '0')
})

test('the security section carries the switch in both languages', () => {
  for (const [locale, texts] of [
    ['zh-CN', zh],
    ['en', en],
  ]) {
    assert.equal(typeof texts.settings.serverInsecureTls, 'string', locale)
    assert.equal(typeof texts.settings.serverInsecureTlsHint, 'string', locale)
    assert.equal(
      typeof texts.settings.serverInsecureTlsWarning,
      'string',
      locale,
    )
    // The hint has to state the risk, not just the switch.
    assert.match(texts.settings.serverInsecureTlsHint, /中间人|man-in-the-middle/i)
  }
  assert.equal(zh.settings.serverInsecureTls, '跳过服务器证书校验')
  assert.equal(en.settings.serverInsecureTls, 'Skip the server certificate check')
})
