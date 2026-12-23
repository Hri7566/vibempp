#pragma once
// MPP client state machine. The websocket + JSON parsing run on the network
// thread; everything here (state, timers, actions) runs on the caller's
// (UI) thread via update().
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/note_quota.h"
#include "net/ws_client.h"
#include "proto/messages.h"
#include "proto/notes.h"
#include "proto/writer.h"
#include "util/color.h"

namespace mpp {

constexpr double kTimingTarget = 1000;  // ms of jitter buffer for remote notes (MPP default)

struct Participant {
  std::string id, user_id, name, color_hex;
  Rgba color;
  bool has_tag = false;
  std::string tag_text;
  Rgba tag_color;
  bool afk = false;
  bool vanished = false;
  float x = 200, y = 100;    // last reported (0-100 = screen percentage)
  float dx = 200, dy = 100;  // smoothed for display
  uint32_t version = 0;      // bumped when name/color/tag change (text caches)
  bool muted_notes = false, muted_chat = false;
};

struct ChatLine {
  uint64_t seq = 0;
  std::string id, author_id, author_user_id, author_name, text, reply_to;
  Rgba author_color;
  bool dm = false;
  std::string dm_other_name;  // dm: the other party (for a DM between others: the recipient)
  std::string dm_other_user_id;
  Rgba dm_other_color;
  bool dm_outgoing = false;
  bool dm_others = false;     // a DM between two other people (admins can see these)
  bool system = false;        // locally generated notice
  bool history = false;       // from the join-time history ("c"), not live
  double t = 0;
};

struct ClientStats {
  uint64_t msgs = 0, notes_in = 0, notes_dropped_late = 0, mouse_in = 0, chat_in = 0;
  double queue_lat_sum_ms = 0, queue_lat_max_ms = 0;  // net thread receive -> UI processing
  uint64_t queue_lat_n = 0;
  uint64_t parse_ns = 0, payloads = 0, payload_bytes = 0;
  // age of note messages when handled: local now - message server time
  double note_age_sum_ms = 0, note_age_max_ms = 0;
  uint64_t note_age_n = 0;
};

class MppClient {
 public:
  struct Options {
    std::string url = "wss://backend.multiplayerpiano.net";
    std::string origin = "https://multiplayerpiano.net";
    std::string token;
    std::string room = "lobby";
    bool insecure = false;
    // one-time Discord OAuth code: sent in the next "hi" instead of the token,
    // then dropped (codes work once; the server replies with a token)
    std::string discord_code;
    // The browser build's navigator.userAgent (empty natively); used to answer
    // challenges that ask for it (see answer_challenge)
    std::string browser_user_agent;
  };

  // The answer to a server's "b" challenge, or "" when it isn't one we know.
  // Known: mpp-server-dev2's basic challenge, which returns "bot" without a
  // navigator.userAgent (us, natively: let in with a temporary BOT tag) and
  // base64(UTF-8 of [true, userAgent]) in a browser (the web build). Others,
  // such as MPP.net's, aren't answered: we don't run server code.
  static std::string answer_challenge(std::string_view code, std::string_view user_agent);

  class Listener {
   public:
    virtual ~Listener() = default;
    // A note to sound + visualize at local time `when_ms` (Clock::ms domain).
    // remote: from the server (false for notes played here). Your own participant
    // id can arrive remotely too: other clients logged into the same account.
    virtual void on_note(const Participant* p, int key, float vel, bool stop, double when_ms, bool remote) {}
    virtual void on_chat(const ChatLine& line) {}
    virtual void on_chat_cleared() {}
    virtual void on_notification(const MsgNotification& n) {}
    virtual void on_channel() {}
    virtual void on_token(const std::string& token) {}
    virtual void on_participant_left(const Participant& p) {}
    // someone new in the list (also everyone in a room you join: compare channel ids)
    virtual void on_participant_joined(const Participant& p) {}
    // a participant's name or color changed (old values given)
    virtual void on_participant_changed(const Participant& p, const std::string& old_name,
                                        const std::string& old_color) {}
    // a "custom" message (after subscribe_custom): sender id and its data as JSON
    virtual void on_custom(const std::string& from, const std::string& data_json) {}
  };

  MppClient();
  ~MppClient();

  void set_listener(Listener* l) { listener_ = l; }
  void connect(Options opt);
  void set_options(Options opt) { opt_ = std::move(opt); }
  void go_offline();  // "Play Alone"
  // Drains network input and runs timers. Call every frame.
  void update(double now_ms);

  // ---- actions -------------------------------------------------------------
  void set_channel(const std::string& id, const ChannelSettings* set = nullptr);
  // New room the way the site makes one: only "visible" is sent, the server decides the rest
  void create_channel(const std::string& id, bool visible);
  // Local playing, with MPP semantics (quota, crownsolo, sustain).
  void press(int key, float vel);
  void release(int key);
  void set_sustain(bool down);
  void set_auto_sustain(bool on);
  bool auto_sustain() const { return auto_sustain_; }
  void set_smooth_cursors(bool on) { smooth_cursors_ = on; }

  void send_chat(std::string_view text, std::string_view reply_to = {});
  void send_dm(std::string_view user_id, std::string_view text, std::string_view reply_to = {});
  void move_mouse(float x, float y);  // percentages
  void set_user(std::string_view name, std::string_view color);
  void set_channel_settings(const ChannelSettings& s);
  void give_crown(std::string_view participant_id);  // "" = drop
  void kickban(std::string_view user_id, int64_t ms);
  void subscribe_room_list(bool on);
  // "custom" messages (used by userscripts, e.g. hats): +custom/-custom, and
  // sending one to everyone subscribed (target_id empty) or one participant
  void subscribe_custom(bool on);
  void send_custom(std::string_view data_json, std::string_view target_id = {});
  // staff actions (the UI only offers them with the matching permission)
  void clear_chat();
  void set_vanish(bool on);
  void set_other_name(std::string_view user_id, std::string_view name);
  void set_other_color(std::string_view user_id, std::string_view color);
  void siteban(std::string_view user_id, int64_t duration_ms, std::string_view reason, std::string_view note);
  void add_system_line(std::string text);

  // ---- state ---------------------------------------------------------------
  enum class Status { Offline, Connecting, Joining, Connected };
  Status status() const { return status_; }
  std::string status_text() const;
  bool online() const { return status_ == Status::Connected || status_ == Status::Joining; }
  const std::string& last_close_reason() const { return last_close_reason_; }

  const ChannelInfo& channel() const { return channel_; }
  const std::string& own_id() const { return own_id_; }
  const std::string& own_user_id() const { return user_.user_id; }
  const Participant* own() const { return find(own_id_); }
  const Participant* find(std::string_view id) const;
  Participant* find_mut(std::string_view id);
  const std::vector<std::unique_ptr<Participant>>& participants() const { return ppl_; }
  bool is_owner() const;
  bool prevents_playing() const;
  bool has_permission(std::string_view p) const;
  const std::deque<ChatLine>& chat() const { return chat_; }
  uint64_t chat_seq() const { return chat_seq_; }
  const std::vector<ChannelInfo>& rooms() const { return rooms_; }
  uint64_t rooms_version() const { return rooms_version_; }
  uint64_t ppl_version() const { return ppl_version_; }
  const NoteQuota& quota() const { return quota_; }
  double server_offset() const { return offset_; }
  double ping_ms() const { return ping_ms_; }
  double server_to_local(double server_ms) const { return server_ms - offset_; }
  const std::string& motd() const { return motd_; }
  const ClientStats& stats() const { return stats_; }
  const WsClient::Stats& net_stats() const { return ws_.stats(); }
  const Options& options() const { return opt_; }

  static constexpr size_t kMaxChat = 500;

  // Test hook: feed messages as if they came from the network.
  void inject(std::vector<ServerMsg>&& msgs, double now_ms);

 private:
  struct Inbound {
    enum Kind : uint8_t { Open, Close, Msg } kind;
    double recv_ms = 0;
    int code = 0;
    std::string reason;
    ServerMsg msg;
  };

  void start_socket();
  void handle(ServerMsg& m, double now);
  void on_open(double now);
  void on_close(int code, const std::string& reason, double now);
  void upsert_participant(const ParticipantInfo& pi);
  void remove_participant(const std::string& id);
  void push_chat(const ChatMessage& cm, bool history = false);
  void note_out(int key, float vel, bool stop);
  void flush_notes(double now);
  void sync_time(double server_t, double echo, bool has_echo, double now);
  void send(std::string s);
  void send_hi();  // token, or a pending one-time Discord code

  Options opt_;
  Listener* listener_ = nullptr;
  WsClient ws_;
  bool want_online_ = false;
  Status status_ = Status::Offline;
  int attempts_ = 0;
  bool was_connected_ = false;
  double reconnect_at_ = 0;
  std::string last_close_reason_;

  std::mutex in_mu_;
  std::vector<Inbound> inbox_, work_;
  std::atomic<uint64_t> parse_ns_{0}, payloads_{0}, payload_bytes_{0};

  // timers
  double last_update_ = 0, hi_pending_at_ = 0;
  std::string challenge_answer_;  // for the next "hi" (answer_challenge)
  double next_ping_ = 0, next_flush_ = 0, next_quota_tick_ = 0, last_mouse_sent_ = 0;
  // mirror of mppnet's server mouse quota (Quota(period 500, limit 10)):
  // moves beyond it are silently dropped there, so never send them
  struct MouseQuota {
    double period = 500, start = -1e18;
    int limit = 10, used = 0;
    bool spend(double now) {
      if (used + 1 <= limit) {
        used++;
        return true;
      }
      if (now - start < period) return false;
      used = 1;
      start = now;
      return true;
    }
  } mouse_quota_;
  float mouse_x_ = 0, mouse_y_ = 0, sent_x_ = -10, sent_y_ = -10;

  // time sync
  double offset_ = 0, offset_target_ = 0, ping_ms_ = 0;
  bool have_offset_ = false;

  // state
  ChannelInfo channel_;
  std::string own_id_;
  ParticipantInfo user_;
  std::vector<std::string> permissions_;
  bool smooth_cursors_ = true;
  std::string motd_;
  std::vector<std::unique_ptr<Participant>> ppl_;
  std::unordered_map<std::string, Participant*> by_id_;
  uint64_t ppl_version_ = 0;
  std::deque<ChatLine> chat_;
  uint64_t chat_seq_ = 0;
  std::vector<ChannelInfo> rooms_;
  uint64_t rooms_version_ = 0;
  bool ls_subscribed_ = false;
  bool custom_subscribed_ = false;
  NoteQuota quota_;

  // local playing
  std::array<bool, kNumKeys> held_{}, sustained_{};
  bool sustain_ = false, auto_sustain_ = false;
  std::vector<out::OutNote> note_buf_;
  double note_buf_time_ = 0;

  ClientStats stats_;
};

}  // namespace mpp
