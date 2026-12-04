import qrcode from 'qrcode-generator'
import { useMemo } from 'react'
import { useTranslation } from 'react-i18next'
import { Modal } from './ui'

/// The connection code a phone scans instead of typing an ID and an address.
///
/// It is shown large on a white field because a phone camera cannot read a
/// 60 px code across a desk, and inverted modules (`#151D2B` on `#EEF3FA`) are
/// outside what many scanners accept. The payload itself is built by
/// `lib/scan-code`; this file only draws it.
export function ScanConnectDialog({
  open,
  payload,
  id,
  endpoint,
  onClose,
}: {
  open: boolean
  payload: string
  id: string
  endpoint: string
  onClose: () => void
}) {
  const { t } = useTranslation()
  const svg = useMemo(() => {
    if (!payload) return ''
    const qr = qrcode(0, 'M')
    qr.addData(payload)
    qr.make()
    return qr.createSvgTag({ cellSize: 6, margin: 3, scalable: true })
  }, [payload])

  return (
    <Modal open={open} title={t('simple.scanTitle')} onClose={onClose}>
      <div className="mx-auto w-[236px] rounded-xl bg-white p-3 shadow-inner [&_svg]:block [&_svg]:h-full [&_svg]:w-full">
        <div
          className="aspect-square w-full"
          // The SVG comes from the QR encoder, not from user input.
          dangerouslySetInnerHTML={{ __html: svg }}
        />
      </div>
      <div className="mt-4 space-y-1.5 text-[11px] leading-relaxed text-muted">
        <div className="flex items-baseline justify-between gap-3">
          <span>{t('simple.scanDeviceId')}</span>
          <span className="font-mono text-[12px] text-ink">{id || '—'}</span>
        </div>
        <div className="flex items-baseline justify-between gap-3">
          <span>{t('simple.scanLanAddress')}</span>
          <span className="font-mono text-[12px] text-ink">{endpoint || '—'}</span>
        </div>
        <p className="pt-1">{t('simple.scanHint')}</p>
        <p className="text-muted/70">{t('simple.scanNoCode')}</p>
      </div>
    </Modal>
  )
}
