#pragma once
// Serializers for client -> server messages. Each returns a complete
// websocket payload (a JSON array holding one message).
#include <cstdint>
#include <string>
#include <string_view>

#include "proto/messages.h"

namespace mpp::out {

struct OutNote {
  uint8_t key;
  bool stop;
  float vel;
  int delay_ms;
};

void escape_into(std::string& o, std::string_view s);  // appends "quoted"
void number_into(std::string& o, double v, int max_decimals = 3);

std::string hi(std::string_view token, std::string_view code = {});  // code: a "b" challenge answer
// "hi" with a Discord OAuth code instead of a token (the server answers with a token)
std::string hi_discord(std::string_view code);
// "custom": data is raw JSON; an empty target_id means everyone subscribed
std::string custom(std::string_view data_json, std::string_view target_id);
std::string ch(std::string_view id, const ChannelSettings* set);
std::string chset(const ChannelSettings& s);
std::string chat(std::string_view message, std::string_view reply_to = {});
std::string dm(std::string_view message, std::string_view user_id, std::string_view reply_to = {});
std::string mouse(float x, float y);
std::string notes(double t, const OutNote* n, size_t count);
std::string userset(std::string_view name, std::string_view color);  // empty = omit
std::string chown(std::string_view id);  // empty id = drop crown
std::string kickban(std::string_view user_id, int64_t ms);
// staff actions (need the matching permission on the server)
std::string vanish(bool on);
// "ch" with only {"visible": v}: the server picks the rest (color...), like the site
std::string ch_visible(std::string_view id, bool visible);
std::string setname(std::string_view user_id, std::string_view name);
std::string setcolor(std::string_view user_id, std::string_view color);
// duration_ms < 0 = permanent
std::string siteban(std::string_view user_id, int64_t duration_ms, std::string_view reason, std::string_view note);
std::string unban(std::string_view user_id);
std::string ping(double e);
std::string simple(std::string_view m);  // "+ls", "-ls", "bye", ...

}  // namespace mpp::out
