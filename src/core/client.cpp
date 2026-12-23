#include "core/client.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "proto/parser.h"
#include "util/clock.h"

namespace mpp {

namespace {
constexpr double kPingInterval = 20000;
constexpr double kFlushInterval = 200;
constexpr double kQuotaTick = 2000;
constexpr double kMouseInterval = 50;
constexpr double kHiGrace = 1000;  // wait this long for a "b" before sending "hi"

std::string_view status_name(MppClient::Status s) {
  switch (s) {
    case MppClient::Status::Offline: return "Offline mode";
    case MppClient::Status::Connecting: return "Connecting...";
    case MppClient::Status::Joining: return "Joining channel...";
    case MppClient::Status::Connected: return "Connected";
  }
  return "";
}

// Truncate to at most n code points without splitting UTF-8 sequences.
std::string_view utf8_prefix(std::string_view s, size_t n) {
  size_t cps = 0, i = 0;
  while (i < s.size()) {
    if (cps == n) return s.substr(0, i);
    unsigned char c = static_cast<unsigned char>(s[i]);
    i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    cps++;
  }
  return s;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r'))
    s.remove_suffix(1);
  return s;
}
}  // namespace

MppClient::MppClient() { note_buf_.reserve(256); }
MppClient::~MppClient() { ws_.stop(); }

std::string MppClient::status_text() const {
  std::string s(status_name(status_));
  if (status_ == Status::Offline && want_online_ && !last_close_reason_.empty())
    s += " (" + last_close_reason_ + ")";
  return s;
}

void MppClient::connect(Options opt) {
  opt_ = std::move(opt);
  want_online_ = true;
  attempts_ = 0;
  start_socket();
}

void MppClient::start_socket() {
  ws_.stop();
  {
    std::lock_guard lk(in_mu_);
    inbox_.clear();
  }
  status_ = Status::Connecting;
  WsClient::Config cfg;
  cfg.url = opt_.url;
  cfg.origin = opt_.origin;
  cfg.insecure = opt_.insecure;
  WsClient::Handlers h;
  h.on_open = [this] {
    std::lock_guard lk(in_mu_);
    inbox_.push_back({Inbound::Open, Clock::ms(), 0, {}, MsgUnknown{}});
  };
  h.on_text = [this](std::string_view text) {
    thread_local Parser parser;
    thread_local std::vector<ServerMsg> parsed;
    parsed.clear();
    auto t0 = std::chrono::steady_clock::now();
    parser.parse(text, parsed);
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    parse_ns_.fetch_add(uint64_t(ns), std::memory_order_relaxed);
    payloads_.fetch_add(1, std::memory_order_relaxed);
    payload_bytes_.fetch_add(text.size(), std::memory_order_relaxed);
    const double now = Clock::ms();
    std::lock_guard lk(in_mu_);
    for (auto& m : parsed) inbox_.push_back({Inbound::Msg, now, 0, {}, std::move(m)});
  };
  h.on_close = [this](int code, const std::string& reason) {
    std::lock_guard lk(in_mu_);
    inbox_.push_back({Inbound::Close, Clock::ms(), code, reason, MsgUnknown{}});
  };
  ws_.start(std::move(cfg), std::move(h));
}

void MppClient::go_offline() {
  want_online_ = false;
  ws_.stop();
  double now = Clock::ms();
  update(now);  // consume the close event
  if (status_ != Status::Offline) on_close(1000, "offline", now);
}

void MppClient::send(std::string s) { ws_.send_text(std::move(s)); }

void MppClient::inject(std::vector<ServerMsg>&& msgs, double now_ms) {
  {
    std::lock_guard lk(in_mu_);
    for (auto& m : msgs) inbox_.push_back({Inbound::Msg, now_ms, 0, {}, std::move(m)});
  }
  update(now_ms);
}

void MppClient::update(double now) {
  if (last_update_ == 0) last_update_ = now;
  const double dt = std::clamp(now - last_update_, 0.0, 250.0);
  last_update_ = now;

  work_.clear();
  {
    std::lock_guard lk(in_mu_);
    work_.swap(inbox_);
  }
  for (auto& in : work_) {
    switch (in.kind) {
      case Inbound::Open: on_open(now); break;
      case Inbound::Close: on_close(in.code, in.reason, now); break;
      case Inbound::Msg: {
        const double lat = now - in.recv_ms;
        stats_.queue_lat_sum_ms += lat;
        stats_.queue_lat_n++;
        if (lat > stats_.queue_lat_max_ms) stats_.queue_lat_max_ms = lat;
        stats_.msgs++;
        handle(in.msg, now);
        break;
      }
    }
  }
  stats_.parse_ns = parse_ns_.load(std::memory_order_relaxed);
  stats_.payloads = payloads_.load(std::memory_order_relaxed);
  stats_.payload_bytes = payload_bytes_.load(std::memory_order_relaxed);

  // reconnect with MPP's backoff table
  if (want_online_ && status_ == Status::Offline && reconnect_at_ && now >= reconnect_at_) {
    reconnect_at_ = 0;
    start_socket();
  }
  if (hi_pending_at_ && now >= hi_pending_at_ && status_ == Status::Joining) {
    hi_pending_at_ = 0;
    send_hi();
  }
  if (online()) {
    if (now >= next_ping_) {
      next_ping_ = now + kPingInterval;
      send(out::ping(now));
    }
    if (now >= next_flush_) {
      next_flush_ = now + kFlushInterval;
      flush_notes(now);
    }
    // paced evenly (period / limit apart) and checked against the server's quota
    if (status_ == Status::Connected && now - last_mouse_sent_ >= kMouseInterval &&
        (std::fabs(mouse_x_ - sent_x_) > 0.1f || std::fabs(mouse_y_ - sent_y_) > 0.1f) &&
        mouse_quota_.spend(now)) {
      last_mouse_sent_ = now;
      sent_x_ = mouse_x_;
      sent_y_ = mouse_y_;
      send(out::mouse(mouse_x_, mouse_y_));
      // the server doesn't echo our own moves: show what everyone else sees
      if (Participant* me = find_mut(own_id_)) {
        me->x = mouse_x_;
        me->y = mouse_y_;
      }
    }
  }
  if (now >= next_quota_tick_) {
    next_quota_tick_ = now + kQuotaTick;
    quota_.tick();
  }
  // smooth time offset and cursors
  if (have_offset_) offset_ += (offset_target_ - offset_) * (1 - std::exp(-dt / 250.0));
  const float a = smooth_cursors_ ? float(1 - std::exp(-dt / 50.0)) : 1.f;
  for (auto& p : ppl_) {
    p->dx += (p->x - p->dx) * a;
    p->dy += (p->y - p->dy) * a;
  }
}

void MppClient::on_open(double now) {
  status_ = Status::Joining;
  was_connected_ = false;
  next_ping_ = now + kPingInterval;
  next_flush_ = now + kFlushInterval;
  note_buf_.clear();
  note_buf_time_ = 0;
  // MPP.net and mpp-server-dev2 send a "b" challenge first; others expect "hi" at once.
  challenge_answer_.clear();
  hi_pending_at_ = now + kHiGrace;
}

void MppClient::on_close(int code, const std::string& reason, double now) {
  const bool was = status_ != Status::Offline;
  status_ = Status::Offline;
  hi_pending_at_ = 0;
  last_close_reason_ = std::to_string(code) + (reason.empty() ? "" : " " + reason);
  for (auto& p : ppl_)
    if (listener_) listener_->on_participant_left(*p);
  ppl_.clear();
  by_id_.clear();
  ppl_version_++;
  own_id_.clear();
  channel_.crown = {};
  quota_.set_params(NoteQuota::kOffline);
  if (!want_online_) return;
  if (was_connected_) attempts_ = 0;
  else attempts_++;
  static constexpr double lut[] = {50, 2500, 10000};
  reconnect_at_ = now + lut[std::min(attempts_, 2)];
  if (was && code >= 4000) add_system_line("Disconnected: " + last_close_reason_);
}

void MppClient::sync_time(double server_t, double echo, bool has_echo, double now) {
  double target;
  if (has_echo && echo > 0 && echo <= now && now - echo < 60000) {
    ping_ms_ = now - echo;
    target = server_t + ping_ms_ / 2 - now;
  } else {
    target = server_t - now;
  }
  offset_target_ = target;
  if (!have_offset_) {
    offset_ = target;
    have_offset_ = true;
  }
}

void MppClient::handle(ServerMsg& msg, double now) {
  std::visit(
      [&](auto& m) {
        using T = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<T, MsgNotes>) {
          stats_.notes_in += m.n.size();
          const double age = now - (m.t - offset_);
          stats_.note_age_sum_ms += age;
          stats_.note_age_n++;
          if (age > stats_.note_age_max_ms) stats_.note_age_max_ms = age;
          const Participant* p = find(m.p);
          // Notes tagged with our own id are from our other connections (the
          // server never echoes a connection's notes back to it): play them.
          if (p && p->muted_notes) return;
          const double base = m.t - offset_ + kTimingTarget - now;
          for (const NoteEvent& n : m.n) {
            double ms = base + n.delay_ms;
            if (ms < 0) ms = 0;
            else if (ms > 10000) {
              stats_.notes_dropped_late++;
              continue;
            }
            if (listener_) listener_->on_note(p, n.key, n.vel, n.stop, now + ms, true);
          }
        } else if constexpr (std::is_same_v<T, MsgMouse>) {
          stats_.mouse_in++;
          if (auto it = by_id_.find(m.id); it != by_id_.end()) {
            it->second->x = m.x;
            it->second->y = m.y;
          }
        } else if constexpr (std::is_same_v<T, MsgChat>) {
          stats_.chat_in++;
          push_chat(m.msg);
        } else if constexpr (std::is_same_v<T, MsgP>) {
          upsert_participant(m.p);
        } else if constexpr (std::is_same_v<T, MsgBye>) {
          remove_participant(m.p);
        } else if constexpr (std::is_same_v<T, MsgCh>) {
          channel_ = std::move(m.ch);
          if (!m.p.empty()) own_id_ = m.p;
          // drop anyone not in the new list, then upsert everyone
          std::unordered_map<std::string_view, bool> keep;
          for (auto& pi : m.ppl) keep[pi.id] = true;
          for (size_t i = ppl_.size(); i-- > 0;)
            if (!keep.count(ppl_[i]->id)) remove_participant(std::string(ppl_[i]->id));
          for (auto& pi : m.ppl) upsert_participant(pi);
          if (status_ == Status::Joining) {
            status_ = Status::Connected;
            was_connected_ = true;
          }
          if (listener_) listener_->on_channel();
        } else if constexpr (std::is_same_v<T, MsgHi>) {
          hi_pending_at_ = 0;
          user_ = m.user;
          permissions_ = m.permissions;
          motd_ = m.motd;
          sync_time(m.t, 0, false, now);
          if (!m.token.empty() && m.token != opt_.token) {
            opt_.token = m.token;
            if (listener_) listener_->on_token(m.token);
          }
          send(out::ch(opt_.room, nullptr));
          if (ls_subscribed_) send(out::simple("+ls"));
          if (custom_subscribed_) send(out::simple("+custom"));
          send(out::ping(now));
        } else if constexpr (std::is_same_v<T, MsgBotChallenge>) {
          // We don't run the server's JS. A challenge we know the meaning of is
          // answered truthfully (answer_challenge); others get "hi" without one.
          challenge_answer_ = answer_challenge(m.code, opt_.browser_user_agent);
          if (hi_pending_at_) {
            hi_pending_at_ = 0;
            send_hi();
          }
        } else if constexpr (std::is_same_v<T, MsgTime>) {
          sync_time(m.t, m.e, m.has_e, now);
        } else if constexpr (std::is_same_v<T, MsgChatHistory>) {
          chat_.clear();
          if (listener_) listener_->on_chat_cleared();
          for (auto& cm : m.c) push_chat(cm, true);
        } else if constexpr (std::is_same_v<T, MsgLs>) {
          if (m.complete) rooms_.clear();
          for (auto& c : m.u) {
            auto it = std::find_if(rooms_.begin(), rooms_.end(), [&](auto& r) { return r.id == c.id; });
            if (it != rooms_.end()) *it = std::move(c);
            else rooms_.push_back(std::move(c));
          }
          rooms_version_++;
        } else if constexpr (std::is_same_v<T, MsgNq>) {
          quota_.set_params({m.allowance, m.max, m.max_hist_len});
        } else if constexpr (std::is_same_v<T, MsgNotification>) {
          if (listener_) listener_->on_notification(m);
        } else if constexpr (std::is_same_v<T, MsgCustom>) {
          if (listener_ && !m.data_json.empty()) listener_->on_custom(m.p, m.data_json);
        }
      },
      msg);
}

void MppClient::upsert_participant(const ParticipantInfo& pi) {
  Participant* p;
  bool fresh = false;
  if (auto it = by_id_.find(pi.id); it != by_id_.end()) {
    p = it->second;
  } else {
    ppl_.push_back(std::make_unique<Participant>());
    p = ppl_.back().get();
    p->id = pi.id;
    by_id_.emplace(p->id, p);
    fresh = true;
  }
  bool changed = fresh;
  const std::string old_name = p->name, old_color = p->color_hex;
  if (!pi.user_id.empty()) p->user_id = pi.user_id;
  if (pi.has_name && pi.name != p->name) {
    p->name = pi.name;
    changed = true;
  }
  if (pi.has_color && pi.color != p->color_hex) {
    p->color_hex = pi.color;
    p->color = hex_or(pi.color, Rgba{0x77, 0x77, 0x77, 255});
    changed = true;
  }
  // like MPP: an update without a tag removes the tag
  if (pi.has_tag != p->has_tag || (pi.has_tag && (pi.tag.text != p->tag_text))) changed = true;
  p->has_tag = pi.has_tag;
  if (pi.has_tag) {
    p->tag_text = pi.tag.text;
    p->tag_color = hex_or(pi.tag.color, Rgba{0x55, 0x55, 0xff, 255});
  }
  p->afk = pi.afk;
  if (pi.vanished != p->vanished) changed = true;
  p->vanished = pi.vanished;
  if (pi.has_xy) {
    p->x = pi.x;
    p->y = pi.y;
    if (fresh) {
      p->dx = p->x;
      p->dy = p->y;
    }
  }
  if (changed) {
    p->version++;
    ppl_version_++;
  }
  if (listener_) {
    if (fresh) listener_->on_participant_joined(*p);
    else if (p->name != old_name || p->color_hex != old_color) listener_->on_participant_changed(*p, old_name, old_color);
  }
}

void MppClient::remove_participant(const std::string& id) {
  auto it = by_id_.find(id);
  if (it == by_id_.end()) return;
  Participant* p = it->second;
  if (listener_) listener_->on_participant_left(*p);
  by_id_.erase(it);
  ppl_.erase(std::find_if(ppl_.begin(), ppl_.end(), [&](auto& u) { return u.get() == p; }));
  ppl_version_++;
}

const Participant* MppClient::find(std::string_view id) const {
  if (id.empty()) return nullptr;
  auto it = by_id_.find(std::string(id));
  return it == by_id_.end() ? nullptr : it->second;
}
Participant* MppClient::find_mut(std::string_view id) { return const_cast<Participant*>(find(id)); }

void MppClient::push_chat(const ChatMessage& cm, bool history) {
  const std::string& author = cm.p.id.empty() ? cm.p.user_id : cm.p.id;
  if (const Participant* p = find(author); p && p->muted_chat) return;
  ChatLine l;
  l.seq = ++chat_seq_;
  l.id = cm.id;
  l.author_id = author;
  l.author_name = cm.p.name;
  l.author_color = hex_or(cm.p.color, Rgba{0x77, 0x77, 0x77, 255});
  l.text = cm.text;
  l.reply_to = cm.reply_to;
  l.history = history;
  l.author_user_id = cm.p.user_id;
  l.dm = cm.dm;
  l.t = cm.t;
  if (cm.dm) {
    auto mine = [&](const ParticipantInfo& pi) {
      return (!pi.user_id.empty() && pi.user_id == user_.user_id) || (!pi.id.empty() && pi.id == own_id_);
    };
    l.dm_outgoing = mine(cm.p) || author == user_.user_id || author == own_id_;
    // neither side is us: an admin seeing someone else's DM (if we don't know
    // who we are yet, assume it's to us)
    l.dm_others = !l.dm_outgoing && !mine(cm.recipient) && !(user_.user_id.empty() && own_id_.empty());
    const ParticipantInfo& other = l.dm_outgoing || l.dm_others ? cm.recipient : cm.p;
    l.dm_other_name = other.name;
    l.dm_other_user_id = other.user_id.empty() ? other.id : other.user_id;
    l.dm_other_color = hex_or(other.color, Rgba{0x77, 0x77, 0x77, 255});
  }
  chat_.push_back(std::move(l));
  if (chat_.size() > kMaxChat) chat_.pop_front();
  if (listener_) listener_->on_chat(chat_.back());
}

void MppClient::add_system_line(std::string text) {
  ChatLine l;
  l.seq = ++chat_seq_;
  l.system = true;
  l.author_name = "vibempp";
  l.author_color = {0xcc, 0xcc, 0xcc, 255};
  l.text = std::move(text);
  chat_.push_back(std::move(l));
  if (chat_.size() > kMaxChat) chat_.pop_front();
  if (listener_) listener_->on_chat(chat_.back());
}

bool MppClient::is_owner() const {
  return channel_.crown.present && !own_id_.empty() && channel_.crown.participant_id == own_id_;
}
bool MppClient::has_permission(std::string_view p) const {
  return std::find(permissions_.begin(), permissions_.end(), p) != permissions_.end();
}
bool MppClient::prevents_playing() const {
  return online() && !is_owner() && channel_.settings.crownsolo && !has_permission("playNotesAnywhere");
}

// ---- local playing ----------------------------------------------------------

void MppClient::note_out(int key, float vel, bool stop) {
  if (!online()) return;
  const double now = Clock::ms();
  int delay = 0;
  if (note_buf_time_ == 0) note_buf_time_ = now;
  else delay = int(now - note_buf_time_);
  note_buf_.push_back({uint8_t(key), stop, vel, delay});
}

void MppClient::flush_notes(double now) {
  if (note_buf_time_ == 0 || note_buf_.empty()) return;
  send(out::notes(note_buf_time_ + offset_, note_buf_.data(), note_buf_.size()));
  note_buf_.clear();
  note_buf_time_ = 0;
}

void MppClient::press(int key, float vel) {
  if (key < 0 || key >= kNumKeys) return;
  if (prevents_playing() || !quota_.spend(1)) return;
  held_[key] = sustained_[key] = true;
  if (listener_) listener_->on_note(own(), key, vel, false, Clock::ms(), false);
  note_out(key, vel, false);
}

void MppClient::release(int key) {
  if (key < 0 || key >= kNumKeys || !held_[key]) return;
  held_[key] = false;
  if (auto_sustain_ || sustain_) {
    sustained_[key] = true;
  } else if (quota_.spend(1)) {
    sustained_[key] = false;
    if (listener_) listener_->on_note(own(), key, 0, true, Clock::ms(), false);
    note_out(key, 0, true);
  }
}

void MppClient::set_sustain(bool down) {
  sustain_ = down;
  if (down || auto_sustain_) return;
  for (int k = 0; k < kNumKeys; k++) {
    if (sustained_[k] && !held_[k]) {
      sustained_[k] = false;
      if (quota_.spend(1)) {
        if (listener_) listener_->on_note(own(), k, 0, true, Clock::ms(), false);
        note_out(k, 0, true);
      }
    }
  }
}

void MppClient::set_auto_sustain(bool on) {
  auto_sustain_ = on;
  if (!on) set_sustain(sustain_);
}

// ---- other actions -----------------------------------------------------------

void MppClient::set_channel(const std::string& id, const ChannelSettings* set) {
  opt_.room = id.empty() ? "lobby" : id;
  if (online()) send(out::ch(opt_.room, set));
}

namespace {
std::string base64_encode(std::string_view in) {
  static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  for (size_t i = 0; i < in.size(); i += 3) {
    const uint32_t b0 = uint8_t(in[i]), b1 = i + 1 < in.size() ? uint8_t(in[i + 1]) : 0,
                   b2 = i + 2 < in.size() ? uint8_t(in[i + 2]) : 0;
    const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
    out += kAlpha[(v >> 18) & 63];
    out += kAlpha[(v >> 12) & 63];
    out += i + 1 < in.size() ? kAlpha[(v >> 6) & 63] : '=';
    out += i + 2 < in.size() ? kAlpha[v & 63] : '=';
  }
  return out;
}
}  // namespace

std::string MppClient::answer_challenge(std::string_view code, std::string_view user_agent) {
  // mpp-server-dev2 "basic": returns "bot" without navigator.userAgent, else
  // btoa(UTF-8 of JSON.stringify([true, navigator.userAgent])). Matched by what
  // it does rather than its exact text, which changes between versions.
  const bool dev2_basic = code.find("navigator.userAgent") != std::string_view::npos &&
                          code.find("return \"bot\"") != std::string_view::npos &&
                          code.find("JSON.stringify([true, navigator.userAgent])") != std::string_view::npos;
  if (!dev2_basic) return {};
  if (user_agent.empty()) return "bot";
  std::string json = "[true,";
  out::escape_into(json, user_agent);
  json += ']';
  return base64_encode(json);
}

void MppClient::send_hi() {
  if (!opt_.discord_code.empty()) {
    send(out::hi_discord(opt_.discord_code));
    opt_.discord_code.clear();  // single use: reconnects use the token the server sends back
  } else {
    send(out::hi(opt_.token, challenge_answer_));
  }
}

void MppClient::create_channel(const std::string& id, bool visible) {
  opt_.room = id.empty() ? "lobby" : id;
  if (online()) send(out::ch_visible(opt_.room, visible));
}

void MppClient::send_chat(std::string_view text, std::string_view reply_to) {
  text = utf8_prefix(trim(text), 512);
  if (text.empty() || status_ != Status::Connected) return;
  send(out::chat(text, reply_to));
}

void MppClient::send_dm(std::string_view user_id, std::string_view text, std::string_view reply_to) {
  text = utf8_prefix(trim(text), 512);
  if (text.empty() || status_ != Status::Connected) return;
  send(out::dm(text, user_id, reply_to));
}

void MppClient::move_mouse(float x, float y) {
  mouse_x_ = x;
  mouse_y_ = y;
}

void MppClient::set_user(std::string_view name, std::string_view color) {
  if (online()) send(out::userset(utf8_prefix(trim(name), 40), color));
}
void MppClient::set_channel_settings(const ChannelSettings& s) {
  if (online()) send(out::chset(s));
}
void MppClient::give_crown(std::string_view participant_id) {
  if (online()) send(out::chown(participant_id));
}
void MppClient::kickban(std::string_view user_id, int64_t ms) {
  if (online()) send(out::kickban(user_id, ms));
}
void MppClient::clear_chat() {
  if (online()) send(out::simple("clearchat"));
}
void MppClient::set_vanish(bool on) {
  if (online()) send(out::vanish(on));
}
void MppClient::set_other_name(std::string_view user_id, std::string_view name) {
  if (online()) send(out::setname(user_id, name));
}
void MppClient::set_other_color(std::string_view user_id, std::string_view color) {
  if (online()) send(out::setcolor(user_id, color));
}
void MppClient::siteban(std::string_view user_id, int64_t duration_ms, std::string_view reason, std::string_view note) {
  if (online()) send(out::siteban(user_id, duration_ms, reason, note));
}
void MppClient::subscribe_custom(bool on) {
  if (custom_subscribed_ == on) return;
  custom_subscribed_ = on;
  if (online()) send(out::simple(on ? "+custom" : "-custom"));
}

void MppClient::send_custom(std::string_view data_json, std::string_view target_id) {
  if (online()) send(out::custom(data_json, target_id));
}

void MppClient::subscribe_room_list(bool on) {
  ls_subscribed_ = on;
  if (online()) send(out::simple(on ? "+ls" : "-ls"));
}

}  // namespace mpp
