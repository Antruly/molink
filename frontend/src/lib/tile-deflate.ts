/// Tile decompression shared by the browser client and its unit tests.
///
/// The host may compress each tile body on the send thread (issue #177) when
/// this page advertised `tile_deflate` in hello. Older hosts and viewers keep
/// the raw/other codecs, so this module is only used for the `deflate_*`
/// codec values the existing capture-side compressor also produces.

/// Whether this page can inflate a deflate tile at all. It gates the
/// `tile_deflate` capability in hello: a browser without
/// `DecompressionStream` must not ask the host to compress, or every tile
/// frame would be dropped by the client's inflate fallback.
export function tileDeflateCapable(): boolean {
  return typeof DecompressionStream !== 'undefined'
}

async function inflateWith(
  data: Uint8Array,
  format: CompressionFormat,
): Promise<Uint8Array> {
  const stream = new Blob([data as BlobPart])
    .stream()
    .pipeThrough(new DecompressionStream(format))
  return new Uint8Array(await new Response(stream).arrayBuffer())
}

/// Inflate one tile body.
///
/// The host normally sends a zlib-wrapped stream (compress2 / deflateInit2
/// with windowBits 15), which is what DecompressionStream("deflate") expects.
/// Some native builds/tiles carry raw deflate instead (the native shell's
/// puff decoder accepts both by checking this same header). A browser given
/// the wrong wrapping throws "TypeError: Failed to Decode Data." for the whole
/// frame, so detect the header and fall back to the other format before
/// giving up.
export async function inflateTile(data: Uint8Array): Promise<Uint8Array> {
  if (data.byteLength === 0) {
    throw new Error('empty compressed tile')
  }
  if (!tileDeflateCapable()) {
    throw new Error('DecompressionStream is unavailable')
  }
  const zlibWrapped =
    data.byteLength >= 2 &&
    (data[0]! & 0x0f) === 8 &&
    (((data[0]! << 8) | data[1]!) % 31) === 0
  const first: CompressionFormat = zlibWrapped ? 'deflate' : 'deflate-raw'
  const second: CompressionFormat = zlibWrapped ? 'deflate-raw' : 'deflate'
  try {
    return await inflateWith(data, first)
  } catch (error) {
    if (data.byteLength < 2) throw error
    return inflateWith(data, second)
  }
}
