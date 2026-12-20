#include "net/ws_frame.h"

#include <cstring>

namespace mpp::ws {

int parse_header(const uint8_t* p, size_t n, FrameHeader& h) {
  if (n < 2) return 0;
  h.fin = (p[0] & 0x80) != 0;
  if (p[0] & 0x70) return -1;  // RSV bits: no extensions negotiated
  h.opcode = p[0] & 0x0F;
  h.masked = (p[1] & 0x80) != 0;
  uint64_t len = p[1] & 0x7F;
  size_t off = 2;
  if (len == 126) {
    if (n < 4) return 0;
    len = (uint64_t(p[2]) << 8) | p[3];
    off = 4;
  } else if (len == 127) {
    if (n < 10) return 0;
    len = 0;
    for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
    if (len >> 63) return -1;
    off = 10;
  }
  if (h.opcode >= 0x8) {  // control frames: <=125 bytes, unfragmented
    if (!h.fin || len > 125) return -1;
    if (h.opcode != kClose && h.opcode != kPing && h.opcode != kPong) return -1;
  } else if (h.opcode > kBinary) {
    return -1;
  }
  if (h.masked) {
    if (n < off + 4) return 0;
    std::memcpy(&h.mask_key, p + off, 4);
    off += 4;
  } else {
    h.mask_key = 0;
  }
  h.payload_len = len;
  h.header_len = off;
  return int(off);
}

void apply_mask(uint8_t* p, size_t n, uint32_t mask_key, size_t offset) {
  uint8_t key[4];
  std::memcpy(key, &mask_key, 4);
  size_t i = 0;
  // align the rotating key to `offset`, then go 8 bytes at a time
  uint8_t rk[8];
  for (int j = 0; j < 8; j++) rk[j] = key[(offset + j) & 3];
  uint64_t k64;
  std::memcpy(&k64, rk, 8);
  for (; i + 8 <= n; i += 8) {
    uint64_t v;
    std::memcpy(&v, p + i, 8);
    v ^= k64;
    std::memcpy(p + i, &v, 8);
  }
  for (; i < n; i++) p[i] ^= key[(offset + i) & 3];
}

void encode_frame(std::string& out, uint8_t opcode, std::string_view payload, bool mask, uint32_t mask_key,
                  bool fin) {
  const size_t len = payload.size();
  uint8_t hdr[14];
  size_t h = 0;
  hdr[h++] = uint8_t((fin ? 0x80 : 0) | (opcode & 0x0F));
  const uint8_t mbit = mask ? 0x80 : 0;
  if (len < 126) {
    hdr[h++] = uint8_t(mbit | len);
  } else if (len <= 0xFFFF) {
    hdr[h++] = uint8_t(mbit | 126);
    hdr[h++] = uint8_t(len >> 8);
    hdr[h++] = uint8_t(len);
  } else {
    hdr[h++] = uint8_t(mbit | 127);
    for (int i = 7; i >= 0; i--) hdr[h++] = uint8_t(uint64_t(len) >> (8 * i));
  }
  if (mask) {
    std::memcpy(hdr + h, &mask_key, 4);
    h += 4;
  }
  const size_t start = out.size();
  out.resize(start + h + len);
  std::memcpy(out.data() + start, hdr, h);
  if (len) std::memcpy(out.data() + start + h, payload.data(), len);
  if (mask) apply_mask(reinterpret_cast<uint8_t*>(out.data() + start + h), len, mask_key, 0);
}

bool Decoder::feed(const uint8_t* data, size_t n, const Sink& sink) {
  // Bytes are appended to one buffer; consumed space is reclaimed lazily so
  // a burst of small frames costs one memmove at most.
  if (pos_ == buf_.size()) {
    buf_.clear();
    pos_ = 0;
  }
  if (pos_ > 0 && pos_ > buf_.size() / 2) {  // compact
    buf_.erase(0, pos_);
    pos_ = 0;
  }
  buf_.append(reinterpret_cast<const char*>(data), n);

  for (;;) {
    uint8_t* p = reinterpret_cast<uint8_t*>(buf_.data()) + pos_;
    const size_t avail = buf_.size() - pos_;
    FrameHeader h;
    int r = parse_header(p, avail, h);
    if (r < 0) return fail("bad frame header");
    if (r == 0) return true;
    if (h.payload_len > max_message_) return fail("frame too large");
    if (avail - h.header_len < h.payload_len) return true;  // wait for more
    uint8_t* pl = p + h.header_len;
    const size_t plen = size_t(h.payload_len);
    if (h.masked) apply_mask(pl, plen, h.mask_key);
    pos_ += h.header_len + plen;

    if (h.opcode >= 0x8) {
      sink({h.opcode, {reinterpret_cast<char*>(pl), plen}});
      continue;
    }
    if (h.opcode == kCont) {
      if (!in_frag_) return fail("continuation without start");
      if (frag_.size() + plen > max_message_) return fail("message too large");
      frag_.append(reinterpret_cast<char*>(pl), plen);
      if (h.fin) {
        in_frag_ = false;
        sink({frag_opcode_, frag_});
        frag_.clear();
      }
      continue;
    }
    if (in_frag_) return fail("new message during fragmented message");
    if (h.fin) {
      sink({h.opcode, {reinterpret_cast<char*>(pl), plen}});
    } else {
      in_frag_ = true;
      frag_opcode_ = h.opcode;
      frag_.assign(reinterpret_cast<char*>(pl), plen);
    }
  }
}

}  // namespace mpp::ws
