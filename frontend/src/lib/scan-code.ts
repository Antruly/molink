/// The text inside the connection QR code on the host's home page.
///
/// The phone reads this in its scanner page: `id` resolves through the
/// directory and `host`/`port` give a same-network shortcut, so one picture
/// carries both ways to reach this machine. The verification code is
/// deliberately absent -- a QR code is a picture that can be photographed and
/// kept, and the code is the one secret the host shows for a reason.
export type ScanCodeInput = {
  id?: string | null
  host?: string | null
  port?: number | null
  name?: string | null
}

const ID_ALPHABET = /[^A-Za-z0-9]/g

export function scanPayload(input: ScanCodeInput): string {
  const params = new URLSearchParams()
  const id = (input.id ?? '').replace(ID_ALPHABET, '').toUpperCase()
  if (id.length === 9) params.set('id', id)
  const host = (input.host ?? '').trim()
  if (host) params.set('host', host)
  if (input.port && Number.isInteger(input.port)) {
    params.set('port', String(input.port))
  }
  const name = (input.name ?? '').trim()
  if (name) params.set('name', name)
  return `molink://connect?${params.toString()}`
}
