#pragma once
// Typed representation of server -> client MPP messages.
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace mpp {

struct Tag {
  std::string text;
  std::string color;
};

struct ParticipantInfo {
  std::string id;  // participant id ("id", falls back to "_id")
  std::string user_id;  // "_id"
  std::string name;
  std::string color;
  bool has_name = false, has_color = false;
  bool has_xy = false;
  float x = 200, y = 100;
  bool has_tag = false;
  Tag tag;
  bool afk = false;
  bool vanished = false;
};

struct ChannelSettings {
  bool visible = true;
  bool chat = true;
  bool crownsolo = false;
  bool no_cussing = false;
  bool lyrical_notes = false;  // "lyrical notes" (not on mppnet; shown if a server sends it)
  bool lobby = false;
  bool noindex = false;
  bool allow_bots = true;
  int limit = 50;
  bool has_limit = false;
  std::string color;   // empty = the server sent none
  std::string color2;  // empty = not set
  std::string owner_id;  // user _id of the room's owner (read only)
};

struct Crown {
  bool present = false;
  std::string participant_id;  // empty = dropped
  std::string user_id;
  double time = 0;
  float start_x = 0, start_y = 0, end_x = 0, end_y = 0;
};

struct ChannelInfo {
  std::string id;
  int count = 0;
  bool banned = false;
  ChannelSettings settings;
  Crown crown;
};

struct NoteEvent {
  uint8_t key;     // 0..87
  bool stop;       // note-off
  float vel;       // 0..1 (note-on only)
  float delay_ms;  // "d"
};

// ---- messages --------------------------------------------------------------
struct MsgHi {
  double t = 0;
  ParticipantInfo user;
  std::string token;
  std::string motd;
  std::vector<std::string> permissions;  // keys with true value
};
struct MsgCh {
  ChannelInfo ch;
  std::vector<ParticipantInfo> ppl;
  std::string p;  // own participant id
};
struct MsgP {
  ParticipantInfo p;
};
struct MsgBye {
  std::string p;
};
struct MsgMouse {
  std::string id;
  float x = 0, y = 0;
};
struct MsgNotes {
  double t = 0;
  std::string p;
  std::vector<NoteEvent> n;
};
struct ChatMessage {
  bool dm = false;
  std::string id;
  std::string text;
  std::string reply_to;
  double t = 0;
  ParticipantInfo p;          // author ("p" for a, "sender" for dm)
  ParticipantInfo recipient;  // dm only
};
struct MsgChat {
  ChatMessage msg;
};
struct MsgChatHistory {
  std::vector<ChatMessage> c;
};
struct MsgTime {
  double t = 0;
  double e = 0;
  bool has_e = false;
};
struct MsgLs {
  bool complete = false;
  std::vector<ChannelInfo> u;
};
struct MsgNq {
  int allowance = 0, max = 0, max_hist_len = 0;
};
struct MsgNotification {
  std::string id, title, text, cls, target;
  double duration = 30000;
};
struct MsgBotChallenge {
  std::string code;
};
struct MsgCustom {
  std::string p;
  std::string data_json;
};
struct MsgUnknown {
  std::string m;
};

using ServerMsg = std::variant<MsgHi, MsgCh, MsgP, MsgBye, MsgMouse, MsgNotes, MsgChat, MsgChatHistory, MsgTime,
                               MsgLs, MsgNq, MsgNotification, MsgBotChallenge, MsgCustom, MsgUnknown>;

}  // namespace mpp
