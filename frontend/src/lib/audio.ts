/// What the session needs from a remote-audio player, whether the bytes on the
/// wire are PCM or Opus. The connection keeps one of these per audio stream and
/// swaps the implementation only when the host names another codec.
export interface AudioPlayer {
  /// True when sound can actually come out now (a suspended context is not).
  readonly running: boolean
  start(): Promise<void>
  reset(): void
  push(data: Uint8Array): void
  setVolume(value: number): void
  stop(): void
}

/// True when this browser can decode Opus packets with WebCodecs. The hello
/// advertises the result, so a browser without `AudioDecoder` keeps receiving
/// PCM and the host never sends it a bitstream it cannot read.
export function opusDecodingAvailable(): boolean {
  return typeof AudioDecoder !== 'undefined'
}

/// Plays interleaved 16-bit PCM from the remote host through Web Audio.
///
/// The host sends one packet per loopback read; buffers are scheduled ahead on
/// the AudioContext clock. A growing backlog means the link is faster than
/// playback, so the queue is trimmed instead of letting latency accumulate.
export class PcmPlayer implements AudioPlayer {
  private context: AudioContext | null = null
  private gain: GainNode | null = null
  private nextTime = 0
  private readonly sampleRate: number
  private readonly channels: number
  private volume: number

  constructor(sampleRate: number, channels: number, volume = 0.8) {
    this.sampleRate = sampleRate
    this.channels = channels
    this.volume = Math.min(1, Math.max(0, volume))
  }

  /// True when the context is actually running. A suspended context (the
  /// autoplay policy holds one created outside a user gesture) still exists,
  /// so "the player exists" is not the same as "sound comes out".
  get running(): boolean {
    return this.context !== null && this.context.state === 'running'
  }

  async start(): Promise<void> {
    if (this.context) {
      // An earlier start created the context under the autoplay policy and got
      // a suspended one. Retry the resume here so a start triggered by a real
      // click can bring it up; without this the player looked "on" and stayed
      // silent until the toggle was closed and reopened.
      await this.resume()
      return
    }
    const context = new AudioContext({ sampleRate: this.sampleRate })
    this.context = context
    this.gain = context.createGain()
    this.gain.gain.value = this.volume
    this.gain.connect(context.destination)
    this.nextTime = context.currentTime + 0.08
    if (context.state === 'suspended') {
      await context.resume().catch(() => undefined)
    }
  }

  /// Resumes a suspended context (call from a user gesture to satisfy the
  /// autoplay policy). Scheduling restarts from now so the buffered silence
  /// of a suspended clock is not played as a burst.
  async resume(): Promise<void> {
    const context = this.context
    if (!context) return
    if (context.state === 'suspended') {
      await context.resume().catch(() => undefined)
    }
    if (context.state === 'running') {
      this.nextTime = context.currentTime + 0.08
    }
  }

  /// Re-anchors scheduling after the host's silence gate reopens (or its
  /// format changed). Buffers already scheduled cannot be recalled, but
  /// starting the next one from "now" stops the muted stretch from being
  /// replayed as a burst once packets resume.
  reset(): void {
    const context = this.context
    if (context) this.nextTime = context.currentTime + 0.08
  }

  push(pcm: Uint8Array): void {
    const context = this.context
    const gain = this.gain
    if (!context || !gain || pcm.byteLength < 2) return
    // A hidden or inactive page can leave the context suspended; without this
    // the stream would schedule buffers into a paused clock and stay silent.
    if (context.state === 'suspended') {
      void context.resume().catch(() => undefined)
    }
    const channels = Math.max(1, this.channels)
    const frames = Math.floor(pcm.byteLength / 2 / channels)
    if (frames <= 0) return
    const view = new DataView(pcm.buffer, pcm.byteOffset, pcm.byteLength)
    const buffer = context.createBuffer(channels, frames, this.sampleRate)
    for (let channel = 0; channel < channels; channel += 1) {
      const target = buffer.getChannelData(channel)
      for (let frame = 0; frame < frames; frame += 1) {
        const offset = (frame * channels + channel) * 2
        target[frame] = view.getInt16(offset, true) / 32768
      }
    }
    const source = context.createBufferSource()
    source.buffer = buffer
    source.connect(gain)
    const now = context.currentTime
    if (this.nextTime < now + 0.02) this.nextTime = now + 0.05
    // More than a second queued means packets arrived late; drop the backlog
    // so audio stays close to the picture.
    if (this.nextTime > now + 1.0) this.nextTime = now + 0.1
    source.start(this.nextTime)
    this.nextTime += buffer.duration
  }

  setVolume(value: number): void {
    this.volume = Math.min(1, Math.max(0, value))
    if (this.gain) this.gain.gain.value = this.volume
  }

  stop(): void {
    const context = this.context
    this.context = null
    this.gain = null
    this.nextTime = 0
    if (context) void context.close().catch(() => undefined)
  }
}

/// Plays Opus packets from the host through WebCodecs and Web Audio.
///
/// The codec change is the whole point: the loopback stream is the same audio,
/// but 60-70 kbps instead of ~384 kbps of raw PCM at the balanced profile. The
/// decoder always emits float PCM at the rate the host encoded, which is also
/// the AudioContext rate, so no resampling happens on this side.
export class OpusPlayer implements AudioPlayer {
  private context: AudioContext | null = null
  private gain: GainNode | null = null
  private decoder: AudioDecoder | null = null
  private nextTime = 0
  /// Microseconds. Every packet is one 20 ms frame, so this just counts frames;
  /// WebCodecs wants a timestamp even though playback schedules by duration.
  private timestamp = 0
  private readonly sampleRate: number
  private readonly channels: number
  private volume: number

  constructor(sampleRate: number, channels: number, volume = 0.8) {
    this.sampleRate = sampleRate
    this.channels = channels
    this.volume = Math.min(1, Math.max(0, volume))
  }

  get running(): boolean {
    return (
      this.context !== null &&
      this.context.state === 'running' &&
      this.decoder !== null &&
      this.decoder.state === 'configured'
    )
  }

  async start(): Promise<void> {
    if (this.context) {
      await this.resume()
      return
    }
    const context = new AudioContext({ sampleRate: this.sampleRate })
    this.context = context
    const gain = context.createGain()
    this.gain = gain
    gain.gain.value = this.volume
    gain.connect(context.destination)
    this.nextTime = context.currentTime + 0.08
    this.decoder = new AudioDecoder({
      output: (data) => this.play(data),
      // A decode error is a broken packet, not a broken page. Dropping it
      // leaves the next 20 ms to resynchronise on its own.
      error: () => undefined,
    })
    this.decoder.configure({
      codec: 'opus',
      sampleRate: this.sampleRate,
      numberOfChannels: this.channels,
    })
    if (context.state === 'suspended') {
      await context.resume().catch(() => undefined)
    }
  }

  async resume(): Promise<void> {
    const context = this.context
    if (!context) return
    if (context.state === 'suspended') {
      await context.resume().catch(() => undefined)
    }
    if (context.state === 'running') {
      this.nextTime = context.currentTime + 0.08
    }
  }

  reset(): void {
    const context = this.context
    if (context) this.nextTime = context.currentTime + 0.08
  }

  push(packet: Uint8Array): void {
    const decoder = this.decoder
    if (!decoder || decoder.state !== 'configured' || packet.byteLength < 2) {
      return
    }
    if (this.context?.state === 'suspended') {
      void this.context.resume().catch(() => undefined)
    }
    const chunk = new EncodedAudioChunk({
      type: 'key',
      timestamp: this.timestamp,
      data: packet,
    })
    this.timestamp += 20000
    try {
      decoder.decode(chunk)
    } catch {
      // A closed decoder during teardown is not worth reporting.
    }
  }

  private play(data: AudioData): void {
    const context = this.context
    const gain = this.gain
    if (!context || !gain) {
      data.close()
      return
    }
    const channels = Math.max(1, data.numberOfChannels)
    const frames = data.numberOfFrames
    const rate = data.sampleRate || this.sampleRate
    const buffer = context.createBuffer(channels, frames, rate)
    for (let channel = 0; channel < channels; channel += 1) {
      const plane = new Float32Array(frames)
      // copyTo hands back the decoder's own float planes; writing them into the
      // AudioBuffer is what makes the Web Audio clock schedule them.
      data.copyTo(plane, { planeIndex: channel, format: 'f32-planar' })
      buffer.getChannelData(channel).set(plane)
    }
    data.close()
    const source = context.createBufferSource()
    source.buffer = buffer
    source.connect(gain)
    const now = context.currentTime
    if (this.nextTime < now + 0.02) this.nextTime = now + 0.05
    if (this.nextTime > now + 1.0) this.nextTime = now + 0.1
    source.start(this.nextTime)
    this.nextTime += buffer.duration
  }

  setVolume(value: number): void {
    this.volume = Math.min(1, Math.max(0, value))
    if (this.gain) this.gain.gain.value = this.volume
  }

  stop(): void {
    const decoder = this.decoder
    this.decoder = null
    if (decoder && decoder.state !== 'closed') {
      decoder.close()
    }
    const context = this.context
    this.context = null
    this.gain = null
    this.nextTime = 0
    this.timestamp = 0
    if (context) void context.close().catch(() => undefined)
  }
}

/// Picks the player the host's welcome asked for. `codec` is absent on hosts
/// that predate Opus, and those still send PCM.
export function createAudioPlayer(
  format: { sampleRate: number; channels: number; codec?: string },
  volume = 0.8,
): AudioPlayer {
  if (format.codec === 'opus' && opusDecodingAvailable()) {
    return new OpusPlayer(format.sampleRate, format.channels, volume)
  }
  return new PcmPlayer(format.sampleRate, format.channels, volume)
}
