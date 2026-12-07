/** Format a host for use in a URL authority (IPv6 literals need brackets). */
export function formatHost(host: string): string {
  const value = host.trim()
  if (value.startsWith('[') && value.endsWith(']')) return value
  return value.includes(':') ? `[${value}]` : value
}

/** Lowercase and drop the brackets around an IPv6 literal. */
export function normalizeHost(host: string): string {
  const value = host.trim().toLowerCase()
  return value.startsWith('[') && value.endsWith(']')
    ? value.slice(1, -1)
    : value
}

/**
 * The address a host actually listened on, rather than the wildcard it was
 * configured with. The core defaults to `::` (dual-stack) and the wildcard is
 * not dialable, so anything that builds a viewer address has to ask the page
 * it was served from instead.
 */
export function isAnyAddressHost(host: string): boolean {
  const value = normalizeHost(host)
  return value === '' || value === '0.0.0.0' || value === '::'
}

/** A peer that is this same machine: loopback name, `127.0.0.0/8` or `::1`. */
export function isLoopbackHost(host: string): boolean {
  const value = normalizeHost(host)
  return (
    value === 'localhost' ||
    value === '::1' ||
    isAnyAddressHost(value) ||
    value.startsWith('127.')
  )
}
