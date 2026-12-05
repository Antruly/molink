// Terminal packet bodies, without a socket, a PTY or a JSON parser.
#include <cstdio>
#include <cstring>
#include <vector>

#include "protocol/terminal_frame.h"

namespace {

using namespace molink::protocol;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

std::vector<uint8_t> bytes(const char* text) {
  return std::vector<uint8_t>(text, text + std::strlen(text));
}

void test_output_round_trip() {
  const std::vector<uint8_t> payload = bytes("hello\r\n");
  const std::vector<uint8_t> body =
      encode_terminal_output(7, 1234, payload.data(), payload.size());
  expect(body.size() == kTerminalOutputHeaderSize + payload.size(),
         "an output body is header plus payload");
  expect(body[0] == kTerminalOutput, "the output kind leads the body");
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "an encoded output body decodes");
  expect(decoded.kind == kTerminalOutput, "the decoded kind is output");
  expect(decoded.id == 7, "the terminal id survives");
  expect(decoded.seq == 1234, "the sequence number survives");
  expect(decoded.len == payload.size(), "the payload length survives");
  expect(decoded.data != nullptr && decoded.data[0] == 'h',
         "the payload points at the first byte");
  expect(std::memcmp(decoded.data, payload.data(), payload.size()) == 0,
         "the payload bytes are unchanged");
}

void test_input_round_trip() {
  const std::vector<uint8_t> payload = {'l', 's', '\r'};
  const std::vector<uint8_t> body =
      encode_terminal_input(3, payload.data(), payload.size());
  expect(body.size() == kTerminalInputHeaderSize + payload.size(),
         "an input body is header plus payload");
  expect(body[0] == kTerminalInput, "the input kind leads the body");
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "an encoded input body decodes");
  expect(decoded.id == 3, "the input id survives");
  expect(decoded.seq == 0, "an input frame carries no sequence number");
  expect(decoded.len == payload.size(), "the input length survives");
  expect(std::memcmp(decoded.data, payload.data(), payload.size()) == 0,
         "the input bytes are unchanged");
}

void test_empty_payload_is_valid() {
  const std::vector<uint8_t> body = encode_terminal_output(1, 0, nullptr, 0);
  expect(body.size() == kTerminalOutputHeaderSize,
         "an empty chunk is just the header");
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "an empty chunk decodes");
  expect(decoded.len == 0, "an empty chunk has no payload");
}

void test_high_ids_and_sequences_survive() {
  const uint64_t id = 0x0102030405060708ull;
  const uint64_t seq = 0xf0e0d0c0b0a09080ull;
  const std::vector<uint8_t> body = encode_terminal_output(id, seq, nullptr, 0);
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "a frame with wide values decodes");
  expect(decoded.id == id, "the id is not truncated to 32 bits");
  expect(decoded.seq == seq, "the sequence number is not truncated");
  // Little-endian on the wire, independent of the host.
  expect(body[1] == 0x08 && body[8] == 0x01, "the id is little-endian");
  expect(body[9] == 0x80 && body[16] == 0xf0,
         "the sequence number is little-endian");
}

void test_truncated_frames_are_rejected() {
  const std::vector<uint8_t> output =
      encode_terminal_output(5, 9, nullptr, 0);
  for (std::size_t len = 0; len < kTerminalOutputHeaderSize; ++len) {
    terminal_body decoded;
    expect(!decode_terminal_body(output.data(), len, decoded),
           "a truncated output header is rejected");
  }
  const std::vector<uint8_t> input = encode_terminal_input(5, nullptr, 0);
  for (std::size_t len = 0; len < kTerminalInputHeaderSize; ++len) {
    terminal_body decoded;
    expect(!decode_terminal_body(input.data(), len, decoded),
           "a truncated input header is rejected");
  }
  terminal_body decoded;
  expect(!decode_terminal_body(nullptr, 0, decoded),
         "a null body is rejected");
}

void test_unknown_kind_and_zero_id_are_rejected() {
  std::vector<uint8_t> body(kTerminalInputHeaderSize, 0);
  body[0] = 0x7f;
  terminal_body decoded;
  expect(!decode_terminal_body(body.data(), body.size(), decoded),
         "an unknown kind is rejected");
  body[0] = kTerminalInput;
  expect(!decode_terminal_body(body.data(), body.size(), decoded),
         "id 0 is rejected: the service numbers terminals from 1");
}

void test_extra_bytes_belong_to_the_payload() {
  // A packet exactly one byte past the header must be read as a one-byte
  // chunk, never as a header with a length field to trust.
  std::vector<uint8_t> body = encode_terminal_input(2, nullptr, 0);
  body.push_back(0x41);
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "a one-byte chunk decodes");
  expect(decoded.len == 1 && decoded.data[0] == 0x41,
         "the trailing byte is the payload");
}

void test_chunk_size_fits_one_packet() {
  expect(kTerminalChunkBytes == 64u * 1024u,
         "one chunk is 64 KiB, well inside the control budget");
  const std::vector<uint8_t> payload(kTerminalChunkBytes, 0x5a);
  const std::vector<uint8_t> body =
      encode_terminal_output(11, 0, payload.data(), payload.size());
  terminal_body decoded;
  expect(decode_terminal_body(body.data(), body.size(), decoded),
         "a full 64 KiB chunk decodes");
  expect(decoded.len == kTerminalChunkBytes, "the full chunk length survives");
  expect(decoded.data[kTerminalChunkBytes - 1] == 0x5a,
         "the last payload byte survives");
}

}  // namespace

int main() {
  test_output_round_trip();
  test_input_round_trip();
  test_empty_payload_is_valid();
  test_high_ids_and_sequences_survive();
  test_truncated_frames_are_rejected();
  test_unknown_kind_and_zero_id_are_rejected();
  test_extra_bytes_belong_to_the_payload();
  test_chunk_size_fits_one_packet();
  if (failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("terminal_frame: %d checks passed\n", checks);
  return 0;
}
