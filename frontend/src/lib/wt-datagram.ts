/// Reassembly of WebTransport datagrams into whole video/audio payloads.
///
/// The host fragments each frame into datagrams with a nine-byte header:
/// one channel byte (0 video, 1 audio), then the frame id (u32 LE), the
/// fragment index (u16 LE) and the fragment count (u16 LE). Video and audio
/// share the datagram path, so each channel gets its own assembler and an
/// interleaved audio packet never tears a video frame apart.

/// Channel byte plus frame id (4), index (2), count (2).
export const kFragmentHeader = 9
export const kChannelVideo = 0
export const kChannelAudio = 1
export const kDatagramPayload = 1100
export const kMaxFrameBytes = 256 * 1024

/// One frame reassembled from the datagrams of a single channel.
export class DatagramAssembler {
  private frameId = 0
  private count = 0
  private parts = new Map<number, Uint8Array>()
  private bytes = 0

  push(data: Uint8Array): Uint8Array | null {
    if (data.length <= kFragmentHeader) return null
    const view = new DataView(data.buffer, data.byteOffset, data.byteLength)
    const frameId = view.getUint32(1, true)
    const index = view.getUint16(5, true)
    const count = view.getUint16(7, true)
    if (count === 0 || index >= count) return null
    if (frameId !== this.frameId) {
      // A newer frame supersedes whatever is still incomplete.
      this.frameId = frameId
      this.count = count
      this.parts = new Map()
      this.bytes = 0
    }
    if (this.count !== count || this.parts.has(index)) return null
    const payload = data.subarray(kFragmentHeader)
    if (this.bytes + payload.length > kMaxFrameBytes) return null
    this.bytes += payload.length
    this.parts.set(index, payload.slice())
    if (this.parts.size !== this.count) return null

    const out = new Uint8Array(this.bytes)
    let offset = 0
    for (const [key, part] of [...this.parts.entries()].sort(
      (a, b) => a[0] - b[0],
    )) {
      void key
      out.set(part, offset)
      offset += part.length
    }
    this.parts = new Map()
    this.bytes = 0
    return out
  }
}
