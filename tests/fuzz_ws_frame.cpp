// libFuzzer: the websocket decoder with fuzzer-chosen chunking. Also checks
// that encode->decode round-trips the payload carried in the input.
#include <cstdint>
#include <cstring>
#include <string>

#include "net/ws_frame.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2) return 0;
  const size_t chunk = 1 + data[0] % 64;
  mpp::ws::Decoder d(1 << 16);
  size_t total = 0;
  auto sink = [&](const mpp::ws::Decoder::Message& m) {
    total += m.payload.size();
    if (m.payload.size() > (1u << 16)) __builtin_trap();
  };
  for (size_t off = 1; off < size; off += chunk)
    if (!d.feed(data + off, std::min(chunk, size - off), sink)) break;

  // round trip
  std::string payload(reinterpret_cast<const char*>(data + 1), size - 1);
  std::string wire;
  uint32_t key;
  std::memcpy(&key, data, std::min<size_t>(4, size));
  mpp::ws::encode_frame(wire, mpp::ws::kBinary, payload, data[0] & 1, key);
  mpp::ws::Decoder d2(1 << 20);
  int got = 0;
  bool ok = d2.feed(reinterpret_cast<const uint8_t*>(wire.data()), wire.size(), [&](auto& m) {
    if (m.payload != payload) __builtin_trap();
    got++;
  });
  if (!ok || got != 1) __builtin_trap();
  return 0;
}
