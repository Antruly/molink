#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace molink::protocol {

/// Terminal bytes carried inside one `terminal_data` MOLK packet.
///
/// The body repeats the framing `/ws/terminal` has used since the terminal
/// channel shipped, so the standalone endpoint and the session connection
/// share one parser:
///
///   output (host -> viewer): [0x01][u64 id][u64 seq][payload]
///   input  (viewer -> host): [0x02][u64 id][payload]
///
/// `seq` is the total number of bytes the host has written to that terminal
/// before this chunk, so it is also the sequence number of the frame's first
/// byte; `term-attach` replays from the last byte the page rendered. The
/// packet direction already says which way the bytes travel, but the kind byte
/// stays: it keeps both paths byte-identical, and a frame that arrives on the
/// wrong direction is rejected instead of being typed into a shell.
inline constexpr uint8_t kTerminalOutput = 0x01;
inline constexpr uint8_t kTerminalInput = 0x02;
inline constexpr std::size_t kTerminalOutputHeaderSize = 1 + 8 + 8;
inline constexpr std::size_t kTerminalInputHeaderSize = 1 + 8;
/// Largest payload put in one packet. Terminal output is a byte stream, not a
/// picture: a 64 KiB chunk keeps one packet well inside the transport's control
/// budget without making a slow viewer wait for a whole ring replay.
inline constexpr std::size_t kTerminalChunkBytes = 64u * 1024u;

struct terminal_body {
  /// `kTerminalOutput` or `kTerminalInput`.
  uint8_t kind = 0;
  uint64_t id = 0;
  /// Only meaningful for output frames; zero for input.
  uint64_t seq = 0;
  const uint8_t* data = nullptr;
  std::size_t len = 0;
};

inline void put_u64le(uint8_t* out, uint64_t value) {
  for (int index = 0; index < 8; ++index) {
    out[index] = static_cast<uint8_t>((value >> (8 * index)) & 0xff);
  }
}

inline uint64_t get_u64le(const uint8_t* in) {
  uint64_t value = 0;
  for (int index = 0; index < 8; ++index) {
    value |= static_cast<uint64_t>(in[index]) << (8 * index);
  }
  return value;
}

/// Decode one body. Returns false for an empty body, an unknown kind, a body
/// shorter than its header, or id 0 — the service numbers sessions from 1, so
/// 0 always means a truncated or hand-built frame. The payload pointer aliases
/// @p data; the caller owns the buffer.
inline bool decode_terminal_body(const uint8_t* data, std::size_t len,
                                 terminal_body& out) {
  out = terminal_body{};
  if (data == nullptr || len == 0) return false;
  const uint8_t kind = data[0];
  if (kind == kTerminalOutput) {
    if (len < kTerminalOutputHeaderSize) return false;
    out.kind = kind;
    out.id = get_u64le(data + 1);
    out.seq = get_u64le(data + 9);
    out.data = data + kTerminalOutputHeaderSize;
    out.len = len - kTerminalOutputHeaderSize;
  } else if (kind == kTerminalInput) {
    if (len < kTerminalInputHeaderSize) return false;
    out.kind = kind;
    out.id = get_u64le(data + 1);
    out.data = data + kTerminalInputHeaderSize;
    out.len = len - kTerminalInputHeaderSize;
  } else {
    return false;
  }
  return out.id != 0;
}

/// Build an input body. An empty payload is still a valid frame: the caller
/// may be flushing nothing, and the service treats it as a no-op.
inline std::vector<uint8_t> encode_terminal_input(uint64_t id,
                                                  const uint8_t* data,
                                                  std::size_t len) {
  std::vector<uint8_t> body(kTerminalInputHeaderSize + len);
  body[0] = kTerminalInput;
  put_u64le(body.data() + 1, id);
  if (len != 0 && data != nullptr) {
    std::memcpy(body.data() + kTerminalInputHeaderSize, data, len);
  }
  return body;
}

/// Build an output body for the chunk starting at sequence number @p seq.
inline std::vector<uint8_t> encode_terminal_output(uint64_t id, uint64_t seq,
                                                   const uint8_t* data,
                                                   std::size_t len) {
  std::vector<uint8_t> body(kTerminalOutputHeaderSize + len);
  body[0] = kTerminalOutput;
  put_u64le(body.data() + 1, id);
  put_u64le(body.data() + 9, seq);
  if (len != 0 && data != nullptr) {
    std::memcpy(body.data() + kTerminalOutputHeaderSize, data, len);
  }
  return body;
}

}  // namespace molink::protocol
