// libFuzzer: arbitrary payloads through the JSON parser and into the client
// state machine (participants, chat, crown, notes, room list...).
#include <cstdint>
#include <string_view>
#include <vector>

#include "core/client.h"
#include "proto/parser.h"

namespace {
struct L : mpp::MppClient::Listener {
  void on_note(const mpp::Participant* p, int key, float vel, bool, double when, bool) override {
    if (key < 0 || key >= mpp::kNumKeys || !(vel >= 0 && vel <= 1) || when != when) __builtin_trap();
    if (p) (void)p->name.size();
  }
};
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static mpp::Parser parser;
  static mpp::MppClient client;
  static L listener;
  client.set_listener(&listener);
  std::vector<mpp::ServerMsg> msgs;
  parser.parse(std::string_view(reinterpret_cast<const char*>(data), size), msgs);
  client.inject(std::move(msgs), 1e12);
  // touch derived state
  (void)client.is_owner();
  (void)client.prevents_playing();
  for (auto& p : client.participants()) (void)p->color.r;
  return 0;
}
