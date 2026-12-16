/// The `display` block `/api/state`, `/api/device`, `/api/info` and `/api/stats`
/// carry: how many monitors the host enumerates and which one is being
/// captured. An empty `items` list means the backend cannot enumerate the
/// layout (a Wayland portal without one), which is not the same as one screen.
export interface HostDisplay {
  count?: number
  current?: number
  width?: number
  height?: number
  scale?: number
  items?: unknown[]
}

export interface DisplayChipInfo {
  count: number
  width: number
  height: number
}

/// The numbers the home page's capture chip prints beside the capture backend:
/// monitor count and the captured monitor's pixel size. Null when the core
/// does not report a usable display block (older core, or a backend that
/// answered 0×0 before its first grab) — the chip then just shows the backend.
export function displayChipInfo(
  display: HostDisplay | null | undefined,
): DisplayChipInfo | null {
  if (!display) return null
  const width = Math.round(Number(display.width))
  const height = Math.round(Number(display.height))
  const count = Math.round(Number(display.count))
  if (!(width > 0) || !(height > 0) || !(count > 0)) return null
  return { count, width, height }
}
