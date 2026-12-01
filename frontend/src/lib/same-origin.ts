/// True when the page is served by the very host it is trying to control.
///
/// That is the normal case for the phone/browser flow: the user opens
/// `http://<host>:<port>/`, the host serves the page, and the page then dials
/// the same address. Routing that through `/ws/direct?host=<same>` makes the
/// host dial its own address, which fails whenever the address is not
/// resolvable from the host itself: a NAT public address without hairpin, an
/// emulator alias such as 10.0.2.2, or a hosts-file name. The session then
/// never starts and the user only sees "waiting for the first frame".
export function isSameOriginTarget(
  pageHost: string,
  pagePort: string,
  host: string,
  port: number,
): boolean {
  if (pageHost === '' || host === '') return false
  const normalize = (value: string) => value.trim().toLowerCase()
  const target = normalize(host)
  const page = normalize(pageHost)

  const hostMatches =
    page === target ||
    // `location.host` keeps IPv6 brackets, a typed address may not.
    page === `[${target}]` ||
    target === `[${page}]`
  if (!hostMatches) return false
  if (pagePort === '') return port === 80 || port === 443
  const parsed = Number.parseInt(pagePort, 10)
  return Number.isFinite(parsed) ? parsed === port : false
}
