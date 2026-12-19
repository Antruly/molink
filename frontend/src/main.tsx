import { StrictMode } from 'react'
import { createRoot } from 'react-dom/client'
import App from './App'
import { initialTheme } from './store/app'
import { installShellKeys } from './lib/shell-keys'
import { installFrameAgeProbe } from './lib/frame-age'
import { installCursorPositionProbe } from './lib/cursor-position-probe'
import './i18n'
import './lib/diag-log'
import './index.css'

// The Android shell's key strip calls window.molinkKeys. Installing it in a
// plain browser is harmless: nothing invokes it there.
installShellKeys()
// Frame ages are only read by a probe (the drag report); installing the
// reader costs one object on `window`.
installFrameAgeProbe()
// The pointer-lock probe reads the host's cursor reports from here, so they
// stay visible after the session moves onto WebTransport.
installCursorPositionProbe()

// Apply the persisted theme before the first paint: the core uses a new port
// every launch, so localStorage is empty on a fresh origin and the theme comes
// from a cookie instead. Without this the app flashes dark first.
document.documentElement.dataset.theme = initialTheme()

const root = document.getElementById('root')
if (!root) throw new Error('root element is missing')

createRoot(root).render(
  <StrictMode>
    <App />
  </StrictMode>,
)
