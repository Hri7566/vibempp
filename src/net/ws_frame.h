#pragma once
// RFC 6455 framing, independent of any socket so it can be unit tested,
// fuzzed and benchmarked in isolation.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace mpp::ws {

enum Opcode : uint8_t { kCont = 0x0, kText = 0x1, kBinary = 0x2, kClose = 0x8, kPing = 0x9, kPong = 0xA };

struct FrameHeader {
  bool fin = false;
  uint8_t opcode = 0;
  bool masked = false;
  uint32_t mask_key = 0;  // bytes in wire order packed little-endian
  uint64_t payload_len = 0;
  size_t header_len = 0;
};

// >0: header length parsed into h; 0: need more bytes; <0: protocol error.
int parse_header(const uint8_t* p, size_t n, FrameHeader& h);

// XOR mask in place. `offset` = position of p[0] within the payload.
void apply_mask(uint8_t* p, size_t n, uint32_t mask_key, size_t offset = 0);

// Appends a complete frame to out. Clients must mask (mask=true).
void encode_frame(std::string& out, uint8_t opcode, std::string_view payload, bool mask, uint32_t mask_key,
                  bool fin = true);

// Incremental decoder: feed raw bytes, get complete (defragmented, unmasked)
// messages. Control frames are delivered immediately even mid-fragment.
class Decoder {
 public:
  struct Message {
    uint8_t opcode;
    std::string_view payload;  // valid only during the callback
  };
  using Sink = std::function<void(const Message&)>;

  explicit Decoder(size_t max_message = 64u << 20) : max_message_(max_message) {}

  // Returns false on protocol error (caller should close the connection).
  bool feed(const uint8_t* data, size_t n, const Sink& sink);
  const char* error() const { return error_; }
  size_t buffered() const { return buf_.size() - pos_; }

 private:
  bool fail(const char* e) {
    error_ = e;
    return false;
  }
  std::string buf_;  // unconsumed raw bytes
  size_t pos_ = 0;
  std::string frag_;  // fragmented message being assembled
  uint8_t frag_opcode_ = 0;
  bool in_frag_ = false;
  size_t max_message_;
  const char* error_ = "";
};

}  // namespace mpp::ws
