// mock_server: a local MPP-protocol server for load and integration tests.
//
// Implements the subset of the multiplayerpiano.net protocol a client needs
// (hi, ch, t, a, dm, n, m, userset, +ls/-ls, chown, chset) and simulates
// configurable bot load: cursors, notes, chat, join/leave churn and renames.
//
//   mock_server --port 8765 --bots 50 --nps 2000 --cursor-hz 20 --chat-ps 5
//
// Single-threaded epoll; prints per-second throughput and a final summary.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include <simdjson.h>

#include "net/ws_frame.h"
#include "proto/notes.h"
#include "proto/writer.h"

using namespace mpp;

namespace {

double now_ms() {
  using namespace std::chrono;
  return duration<double, std::milli>(system_clock::now().time_since_epoch()).count();
}

volatile std::sig_atomic_t g_stop = 0;

struct Opts {
  int port = 8765;
  int bots = 0;
  double nps = 0;  // note-ons per second across all bots
  double cursor_hz = 20;
  double chat_ps = 0;
  double churn_ps = 0;   // bots leaving+rejoining per second
  double rename_ps = 0;  // bot name/color changes per second
  bool batch = false;    // bundle each tick's messages into one frame per client
  bool send_b = false;   // send a "b" challenge first like MPP.net
  double duration = 0;   // seconds; 0 = until SIGINT
  std::string bot_room = "lobby";
  int rooms = 30;        // extra fake rooms in the room list
  bool quiet = false;
  bool admin = false;    // grant every staff permission in "hi"
  std::string notify_target;  // send a "notification" aimed at this CSS selector on join
};

struct Participant {
  std::string id, name, color;
  float x = 200, y = 100;
  bool afk = false;
};
bool g_afk = false;  // --afk: every third bot is away (the site's AFK tag)

// --session-ids: participant ids ("id") differ from user ids ("_id"), like
// MPP servers that use the participant id as a per-connection session id.
bool g_session_ids = false;
bool g_room_notices = false;
bool g_same_account = false;
bool g_custom_ids = false;  // bots get custom ids like "bot3" (some real accounts have these)
bool g_hats = false;  // --hats: bots answer MPP hats queries (github.com/Hri7566/hats) with a hat  // --same-account: every client connection shares one participant id (one account, many tabs)  // --room-notices: rooms are crownsolo + "no cussing" + "lyrical notes"
std::string uid_of(const std::string& pid) {
  if (!g_session_ids) return pid;
  return std::string(pid.rbegin(), pid.rend());  // different, still 24 hex chars
}

std::string participant_json(const Participant& p) {
  std::string s = "{\"_id\":";
  out::escape_into(s, uid_of(p.id));
  s += ",\"id\":";
  out::escape_into(s, p.id);
  s += ",\"name\":";
  out::escape_into(s, p.name);
  s += ",\"color\":";
  out::escape_into(s, p.color);
  s += ",\"x\":";
  out::number_into(s, p.x, 2);
  s += ",\"y\":";
  out::number_into(s, p.y, 2);
  if (p.afk) s += ",\"afk\":true";
  s += '}';
  return s;
}

struct Conn {
  int fd;
  std::string rbuf_http;
  bool upgraded = false;
  ws::Decoder dec{1 << 20};
  std::string wbuf;
  size_t woff = 0;
  bool said_hi = false;
  bool ls = false;
  bool custom = false;  // +custom
  bool closing = false;
  std::string room;
  Participant p;
  uint64_t msgs_in = 0;
};

struct Room {
  std::string id;
  std::string color = "#3b5054", color2;
  bool visible = true, chat = true, crownsolo = g_room_notices, lobby = false;
  bool no_cussing = g_room_notices, lyrical = g_room_notices;
  int limit = 50;
  std::string crown_owner;  // participant id or empty
  double crown_time = 0;
  std::vector<std::string> chat_history;  // raw "a" objects
};

class Server {
 public:
  explicit Server(Opts o) : o_(std::move(o)), rng_(1234) {}

  int run() {
    signal(SIGPIPE, SIG_IGN);
    lfd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(o_.port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || listen(lfd_, 128) < 0) {
      std::perror("bind/listen");
      return 1;
    }
    ep_ = epoll_create1(0);
    epoll_event ev{EPOLLIN, {.fd = lfd_}};
    epoll_ctl(ep_, EPOLL_CTL_ADD, lfd_, &ev);

    rooms_[o_.bot_room].id = o_.bot_room;
    rooms_[o_.bot_room].lobby = o_.bot_room == "lobby";
    rooms_[o_.bot_room].color = "#73b3cc";
    rooms_[o_.bot_room].color2 = "#273546";
    for (int i = 0; i < o_.rooms; i++) {
      Room r;
      r.id = "Fake room " + std::to_string(i) + (i % 5 == 0 ? " ✧ピアノ✧" : "");
      char c[8];
      std::snprintf(c, sizeof c, "#%06x", unsigned(rng_() & 0xFFFFFF));
      r.color = c;
      r.visible = i % 4 != 3;  // some hidden rooms: listed only for --admin
      rooms_[r.id] = r;
    }
    for (int i = 0; i < o_.bots; i++) bots_.push_back(make_bot(i));
    if (!o_.quiet) std::fprintf(stderr, "mock_server listening on ws://127.0.0.1:%d (%d bots)\n", o_.port, o_.bots);

    const double t0 = now_ms();
    double next_tick = t0, next_report = t0 + 1000;
    epoll_event evs[64];
    while (!g_stop) {
      const double now = now_ms();
      if (o_.duration > 0 && now - t0 >= o_.duration * 1000) break;
      int timeout = int(std::max(0.0, std::min(next_tick, next_report) - now));
      int n = epoll_wait(ep_, evs, 64, timeout);
      for (int i = 0; i < n; i++) {
        if (evs[i].data.fd == lfd_) accept_all();
        else on_io(evs[i].data.fd, evs[i].events);
      }
      const double t = now_ms();
      if (t >= next_tick) {
        tick(t, t - (next_tick - 10));
        next_tick += 10;
        if (next_tick < t) next_tick = t + 10;
      }
      if (t >= next_report) {
        report(false);
        next_report += 1000;
      }
    }
    report(true);
    return 0;
  }

 private:
  Participant make_bot(int i) {
    Participant p;
    char id[25];
    std::snprintf(id, sizeof id, "b0%022x", unsigned(i * 2654435761u));
    p.id = g_custom_ids ? "bot" + std::to_string(i) : std::string(id);
    p.name = "Bot " + std::to_string(i) + (i % 9 == 0 ? " ♫ 鍵盤 🎹" : "");
    // a few names from scripts system fonts may not cover (font fallback testing)
    if (i % 9 == 1) p.name = "ꦲꦤꦕꦫꦏ ᚠᚢᚦ ⰀⰁⰂ 𝔐𝔭𝔭";
    if (i % 9 == 2) p.name = "ཀཁག ሀሁሂ កខគ";
    char c[8];
    std::snprintf(c, sizeof c, "#%06x", unsigned(rng_() & 0xFFFFFF));
    p.color = c;
    p.afk = g_afk && i % 3 == 1;
    p.x = float(rng_() % 100);
    p.y = float(rng_() % 100);
    return p;
  }

  void accept_all() {
    for (;;) {
      int fd = accept4(lfd_, nullptr, nullptr, SOCK_NONBLOCK);
      if (fd < 0) return;
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      auto c = std::make_unique<Conn>();
      c->fd = fd;
      char id[25];
      std::snprintf(id, sizeof id, "c0%022x", g_same_account ? 1u : unsigned(++next_id_ * 2246822519u));
      c->p.id = id;
      c->p.name = "Anonymous";
      c->p.color = "#8f8fff";
      epoll_event ev{EPOLLIN | EPOLLOUT | EPOLLET, {.fd = fd}};
      epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
      conns_[fd] = std::move(c);
    }
  }

  void close_conn(int fd) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    Conn& c = *it->second;
    if (!c.room.empty()) broadcast(c.room, "[{\"m\":\"bye\",\"p\":\"" + c.p.id + "\"}]", &c);
    epoll_ctl(ep_, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    conns_.erase(it);
  }

  void send_raw(Conn& c, std::string_view frame_payload) {
    if (c.closing) return;
    ws::encode_frame(c.wbuf, ws::kText, frame_payload, false, 0);
    frames_out_++;
    bytes_out_ += frame_payload.size();
    if (c.wbuf.size() - c.woff > max_backlog_) max_backlog_ = c.wbuf.size() - c.woff;
    if (c.wbuf.size() - c.woff > (256u << 20)) {  // client can't keep up: drop it
      std::fprintf(stderr, "dropping slow client fd=%d (backlog %zu MiB)\n", c.fd, (c.wbuf.size() - c.woff) >> 20);
      c.closing = true;
    }
  }

  void flush(Conn& c) {
    while (c.woff < c.wbuf.size()) {
      ssize_t w = ::send(c.fd, c.wbuf.data() + c.woff, c.wbuf.size() - c.woff, MSG_NOSIGNAL);
      if (w <= 0) break;
      c.woff += size_t(w);
    }
    if (c.woff == c.wbuf.size()) {
      c.wbuf.clear();
      c.woff = 0;
    } else if (c.woff > (1u << 20)) {
      c.wbuf.erase(0, c.woff);
      c.woff = 0;
    }
  }

  // Per-client outbound message queue: either one frame per message (like
  // the real server) or bundled per tick (--batch).
  std::unordered_map<int, std::string> pending_;
  void queue(Conn& c, std::string_view msg_obj) {
    if (o_.batch) {
      std::string& p = pending_[c.fd];
      p += p.empty() ? "[" : ",";
      p += msg_obj;
    } else {
      std::string s;
      s.reserve(msg_obj.size() + 2);
      s += '[';
      s += msg_obj;
      s += ']';
      send_raw(c, s);
    }
  }
  void flush_pending() {
    for (auto& [fd, p] : pending_) {
      if (p.empty()) continue;
      p += ']';
      if (auto it = conns_.find(fd); it != conns_.end()) send_raw(*it->second, p);
      p.clear();
    }
  }

  void broadcast(const std::string& room, std::string_view framed, Conn* except) {
    // `framed` is a complete array payload; strip [ ] for queueing
    std::string_view obj = framed.substr(1, framed.size() - 2);
    for (auto& [fd, c] : conns_)
      if (c.get() != except && c->room == room && c->said_hi) queue(*c, obj);
  }

  std::string channel_json(const Room& r, size_t count) {
    std::string s = "{\"_id\":";
    out::escape_into(s, r.id);
    s += ",\"id\":";
    out::escape_into(s, r.id);
    s += ",\"count\":" + std::to_string(count) + ",\"settings\":{\"visible\":" + (r.visible ? "true" : "false") +
         ",\"chat\":" + (r.chat ? "true" : "false") + ",\"crownsolo\":" + (r.crownsolo ? "true" : "false") +
         ",\"limit\":" + std::to_string(r.limit) + (r.lobby ? ",\"lobby\":true" : "") +
         (r.no_cussing ? ",\"no cussing\":true" : "") + (r.lyrical ? ",\"lyrical notes\":true" : "") + ",\"color\":";
    out::escape_into(s, r.color);
    if (!r.color2.empty()) {
      s += ",\"color2\":";
      out::escape_into(s, r.color2);
    }
    s += "}";
    if (!r.lobby) {
      s += ",\"crown\":{\"userId\":\"" + uid_of(r.crown_owner) + "\",";
      if (!r.crown_owner.empty()) s += "\"participantId\":\"" + r.crown_owner + "\",";
      s += "\"time\":" + std::to_string(int64_t(r.crown_time)) +
           ",\"startPos\":{\"x\":50,\"y\":50},\"endPos\":{\"x\":50,\"y\":80}}";
    }
    s += "}";
    return s;
  }

  size_t room_count(const std::string& id) {
    size_t n = id == o_.bot_room ? bots_.size() : 0;
    for (auto& [fd, c] : conns_)
      if (c->room == id) n++;
    return n;
  }

  void send_ch(Conn& c) {
    Room& r = rooms_[c.room];
    std::string s = "{\"m\":\"ch\",\"p\":\"" + c.p.id + "\",\"ch\":" + channel_json(r, room_count(c.room)) + ",\"ppl\":[";
    bool first = true;
    auto add = [&](const Participant& p) {
      if (!first) s += ',';
      first = false;
      s += participant_json(p);
    };
    if (c.room == o_.bot_room)
      for (auto& b : bots_) add(b);
    for (auto& [fd, o] : conns_)
      if (o->room == c.room) add(o->p);
    s += "]}";
    queue(c, s);
  }

  void broadcast_ch(const std::string& room) {
    for (auto& [fd, c] : conns_)
      if (c->room == room) send_ch(*c);
  }

  void handle(Conn& c, std::string_view text) {
    simdjson::dom::element root;
    if (parser_.parse(text.data(), text.size()).get(root)) return;
    simdjson::dom::array arr;
    if (root.get_array().get(arr)) return;
    const double now = now_ms();
    for (simdjson::dom::element el : arr) {
      simdjson::dom::object o;
      if (el.get_object().get(o)) continue;
      std::string_view m;
      if (o["m"].get_string().get(m)) continue;
      c.msgs_in++;
      msgs_in_++;
      if (m == "hi") {
        c.said_hi = true;
        if (!o_.quiet) {
          std::string_view tok;
          if (o["token"].get_string().get(tok)) tok = "";
          std::string_view code;
          if (o["login"]["code"].get_string().get(code)) code = "";
          std::fprintf(stderr, "hi from client %s (token: %s%s%s)\n", c.p.id.c_str(),
                       tok.empty() ? "none" : std::string(tok).c_str(), code.empty() ? "" : ", discord code: ",
                       std::string(code).c_str());
        }
        std::string s = "{\"m\":\"hi\",\"t\":" + std::to_string(int64_t(now)) +
                        ",\"u\":{\"_id\":\"" + uid_of(c.p.id) + "\",\"name\":\"" + c.p.name + "\",\"color\":\"" + c.p.color +
                        "\"},\"permissions\":" +
                        std::string(o_.admin ? R"({"clearChat":true,"vanish":true,"chsetAnywhere":true,"chownAnywhere":true,"siteBan":true,"siteBanAnyReason":true,"siteBanAnyDuration":true,"usersetOthers":true,"playNotesAnywhere":true})"
                                             : "{}") +
                        ",\"token\":\"mock-token-" + c.p.id + "\",\"motd\":\"mock server\"}";
        queue(c, s);
      } else if (m == "clearchat" || m == "v" || m == "setname" || m == "setcolor" || m == "siteban" ||
                 m == "kickban") {
        if (!o_.quiet) std::fprintf(stderr, "staff/owner msg: %s\n", std::string(simdjson::minify(el)).c_str());
        if (m == "v" && !c.room.empty()) {
          bool v = false;
          if (o["vanish"].get_bool().get(v)) v = false;
          std::string pj = participant_json(c.p);
          if (v) pj.insert(1, "\"vanished\":true,");
          broadcast(c.room, "[{\"m\":\"p\"," + pj.substr(1) + "]", nullptr);
        }
        if (m == "clearchat" && !c.room.empty()) {
          rooms_[c.room].chat_history.clear();
          broadcast(c.room, R"([{"m":"c","c":[]}])", nullptr);
        }
      } else if (m == "t") {
        double e = 0;
        if (o["e"].get_double().get(e)) e = 0;
        queue(c, "{\"m\":\"t\",\"t\":" + std::to_string(int64_t(now)) + ",\"e\":" + std::to_string(int64_t(e)) + "}");
      } else if (m == "ch") {
        std::string_view id;
        if (o["_id"].get_string().get(id)) continue;
        std::string old = c.room;
        c.room = std::string(id);
        Room& r = rooms_[c.room];
        if (r.id.empty()) {
          r.id = c.room;
          r.crown_owner = c.p.id;
          simdjson::dom::object set;
          if (!o["set"].get_object().get(set)) {
            bool v;
            if (!set["visible"].get_bool().get(v)) r.visible = v;
          }
        }
        if (!old.empty()) broadcast(old, "[{\"m\":\"bye\",\"p\":\"" + c.p.id + "\"}]", &c);
        send_ch(c);
        broadcast(c.room, "[{\"m\":\"p\"," + participant_json(c.p).substr(1) + "]", &c);
        std::string hist = "{\"m\":\"c\",\"c\":[";
        for (size_t i = 0; i < r.chat_history.size(); i++) hist += (i ? "," : "") + r.chat_history[i];
        hist += "]}";
        queue(c, hist);
        queue(c, R"({"m":"nq","allowance":8000,"max":24000,"maxHistLen":3})");
        if (!o_.notify_target.empty()) {
          std::string n = R"({"m":"notification","id":"mock","title":"Hello","text":"This notification points at )";
          n += o_.notify_target + R"(","duration":20000,"target":)";
          out::escape_into(n, o_.notify_target);
          queue(c, n + "}");
        }
      } else if (m == "a") {
        std::string_view msg;
        if (o["message"].get_string().get(msg) || c.room.empty()) continue;
        if (!o_.quiet) std::fprintf(stderr, "chat from %s: %.*s\n", c.p.id.c_str(), int(msg.size()), msg.data());
        std::string a = "{\"m\":\"a\",\"id\":\"" + std::to_string(++chat_id_) + "\",\"t\":" + std::to_string(int64_t(now)) +
                        ",\"a\":";
        out::escape_into(a, msg);
        std::string_view reply_to;
        if (!o["reply_to"].get_string().get(reply_to) && !reply_to.empty()) {
          a += ",\"r\":";
          out::escape_into(a, reply_to);
          if (!o_.quiet) std::fprintf(stderr, "  (reply to %.*s)\n", int(reply_to.size()), reply_to.data());
        }
        a += ",\"p\":" + participant_json(c.p) + "}";
        add_history(rooms_[c.room], a);
        broadcast(c.room, "[" + a + "]", nullptr);
      } else if (m == "n") {
        if (c.room.empty()) continue;
        simdjson::dom::element n;
        if (o["n"].get(n)) continue;
        double t = now;
        if (o["t"].get_double().get(t)) t = now;
        notes_relayed_++;
        std::string s = "{\"m\":\"n\",\"t\":" + std::to_string(int64_t(t)) + ",\"p\":\"" + c.p.id +
                        "\",\"n\":" + std::string(simdjson::minify(n)) + "}";
        broadcast(c.room, "[" + s + "]", &c);
      } else if (m == "m") {
        double x = 0, y = 0;
        if (o["x"].get_double().get(x)) x = 0;
        if (o["y"].get_double().get(y)) y = 0;
        c.p.x = float(x);
        c.p.y = float(y);
        if (c.room.empty()) continue;
        std::string s = "{\"m\":\"m\",\"id\":\"" + c.p.id + "\",\"x\":";
        out::number_into(s, x, 2);
        s += ",\"y\":";
        out::number_into(s, y, 2);
        s += '}';
        broadcast(c.room, "[" + s + "]", &c);
      } else if (m == "userset") {
        simdjson::dom::object set;
        if (o["set"].get_object().get(set)) continue;
        std::string_view v;
        if (!set["name"].get_string().get(v)) c.p.name = std::string(v);
        if (!set["color"].get_string().get(v)) c.p.color = std::string(v);
        if (!c.room.empty()) broadcast(c.room, "[{\"m\":\"p\"," + participant_json(c.p).substr(1) + "]", nullptr);
      } else if (m == "+custom" || m == "-custom") {
        c.custom = m == "+custom";
      } else if (m == "custom") {
        // like mppnet: relay to subscribed connections in the room (mode subscribed / id)
        simdjson::dom::element data;
        simdjson::dom::object target;
        if (o["data"].get(data) || o["target"].get_object().get(target)) continue;
        std::string_view mode, to;
        if (target["mode"].get_string().get(mode)) continue;
        if (mode == "id" && target["id"].get_string().get(to)) continue;
        const std::string data_s(simdjson::minify(data));
        const std::string s = "{\"m\":\"custom\",\"data\":" + data_s + ",\"p\":\"" + c.p.id + "\"}";
        for (auto& [fd, oc] : conns_)
          if (oc.get() != &c && oc->custom && oc->room == c.room && (mode == "subscribed" || oc->p.id == to)) queue(*oc, s);
        // bots with hats: answer queries addressed to them
        if (g_hats && mode == "id" && data_s.find("\"hat_query\"") != std::string::npos) {
          static const char* kHats[] = {"tophat", "wizard", "cowboy", "party_hat", "viking", "santa", "chef", "witch"};
          for (size_t i = 0; i < bots_.size(); i++)
            if (bots_[i].id == to) {
              queue(c, "{\"m\":\"custom\",\"data\":{\"m\":\"hat_query_reply\",\"hat\":\"" +
                           std::string(kHats[i % (sizeof kHats / sizeof *kHats)]) + "\"},\"p\":\"" + bots_[i].id + "\"}");
            }
        }
      } else if (m == "+ls" || m == "-ls") {
        c.ls = m == "+ls";
        if (c.ls) {
          std::string s = "{\"m\":\"ls\",\"c\":true,\"u\":[";
          bool first = true;
          for (auto& [id, r] : rooms_) {
            if (!r.visible && !o_.admin && id != c.room) continue;  // like mppnet: hidden rooms only for admins
            if (!first) s += ',';
            first = false;
            s += channel_json(r, std::max<size_t>(room_count(id), id.size() % 7));
          }
          s += "]}";
          queue(c, s);
        }
      } else if (m == "chown") {
        Room& r = rooms_[c.room];
        if (r.crown_owner != c.p.id && !(r.crown_owner.empty())) continue;
        std::string_view id;
        r.crown_owner = o["id"].get_string().get(id) ? "" : std::string(id);
        r.crown_time = now;
        broadcast_ch(c.room);
      } else if (m == "chset") {
        Room& r = rooms_[c.room];
        if (r.crown_owner != c.p.id) continue;
        simdjson::dom::object set;
        if (o["set"].get_object().get(set)) continue;
        std::string_view v;
        bool b;
        int64_t lim;
        if (!set["color"].get_string().get(v)) r.color = std::string(v);
        r.color2 = set["color2"].get_string().get(v) ? "" : std::string(v);
        if (!set["visible"].get_bool().get(b)) r.visible = b;
        if (!set["chat"].get_bool().get(b)) r.chat = b;
        if (!set["crownsolo"].get_bool().get(b)) r.crownsolo = b;
        if (!set["limit"].get_int64().get(lim)) r.limit = int(lim);
        broadcast_ch(c.room);
      } else if (m == "dm") {
        std::string_view msg, to;
        if (o["message"].get_string().get(msg) || o["_id"].get_string().get(to)) continue;
        Participant target{std::string(to), "?", "#777"};
        for (auto& b : bots_)
          if (uid_of(b.id) == to) target = b;
        for (auto& [fd, oc] : conns_)
          if (uid_of(oc->p.id) == to) target = oc->p;
        std::string s = "{\"m\":\"dm\",\"id\":\"" + std::to_string(++chat_id_) + "\",\"t\":" +
                        std::to_string(int64_t(now)) + ",\"a\":";
        out::escape_into(s, msg);
        s += ",\"sender\":" + participant_json(c.p) + ",\"recipient\":" + participant_json(target) + "}";
        queue(c, s);
        for (auto& [fd, oc] : conns_)
          if (oc.get() != &c && (uid_of(oc->p.id) == to || (o_.admin && oc->room == c.room && oc->said_hi)))
            queue(*oc, s);
      } else if (m == "bye") {
        c.closing = true;
      }
    }
  }

  void add_history(Room& r, std::string a) {
    r.chat_history.push_back(std::move(a));
    if (r.chat_history.size() > 32) r.chat_history.erase(r.chat_history.begin());
  }

  void on_io(int fd, uint32_t events) {
    auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    Conn& c = *it->second;
    if (events & (EPOLLERR | EPOLLHUP)) return close_conn(fd);
    if (events & EPOLLIN) {
      char buf[65536];
      for (;;) {
        ssize_t r = ::recv(fd, buf, sizeof buf, 0);
        if (r == 0) return close_conn(fd);
        if (r < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          return close_conn(fd);
        }
        bytes_in_ += size_t(r);
        if (!c.upgraded) {
          c.rbuf_http.append(buf, size_t(r));
          size_t e = c.rbuf_http.find("\r\n\r\n");
          if (e == std::string::npos) continue;
          if (!handshake(c)) return close_conn(fd);
          std::string rest = c.rbuf_http.substr(e + 4);
          c.rbuf_http.clear();
          c.upgraded = true;
          if (o_.send_b) queue(c, R"({"m":"b","code":"~return 'not evaluated by native clients'"})");
          if (!rest.empty() && !feed(c, rest.data(), rest.size())) return close_conn(fd);
        } else if (!feed(c, buf, size_t(r))) {
          return close_conn(fd);
        }
      }
    }
    flush_pending();
    flush(c);
    if (c.closing && c.wbuf.empty()) close_conn(fd);
  }

  bool feed(Conn& c, const char* d, size_t n) {
    return c.dec.feed(reinterpret_cast<const uint8_t*>(d), n, [&](const ws::Decoder::Message& m) {
      frames_in_++;
      if (m.opcode == ws::kText) handle(c, m.payload);
      else if (m.opcode == ws::kClose) c.closing = true;
      else if (m.opcode == ws::kPing) {
        ws::encode_frame(c.wbuf, ws::kPong, m.payload, false, 0);
      }
    });
  }

  bool handshake(Conn& c) {
    std::string lower = c.rbuf_http;
    for (auto& ch : lower) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    size_t p = lower.find("sec-websocket-key:");
    if (p == std::string::npos) return false;
    p += 18;
    while (c.rbuf_http[p] == ' ') p++;
    std::string key = c.rbuf_http.substr(p, c.rbuf_http.find("\r\n", p) - p);
    key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char sha[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(key.data()), key.size(), sha);
    char b64[64];
    EVP_EncodeBlock(reinterpret_cast<unsigned char*>(b64), sha, SHA_DIGEST_LENGTH);
    std::string resp = std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n") +
                       "Sec-WebSocket-Accept: " + b64 + "\r\n\r\n";
    c.wbuf += resp;
    return true;
  }

  // ---- bot simulation (every 10 ms) ---------------------------------------
  void tick(double now, double dt) {
    std::vector<Conn*> watchers;
    for (auto& [fd, c] : conns_)
      if (c->room == o_.bot_room && c->said_hi) watchers.push_back(c.get());
    if (!bots_.empty() && !watchers.empty()) {
      auto to_all = [&](const std::string& obj) {
        for (Conn* c : watchers) queue(*c, obj);
      };
      // cursors
      cursor_acc_ += o_.cursor_hz * double(bots_.size()) * dt / 1000.0;
      for (; cursor_acc_ >= 1; cursor_acc_ -= 1) {
        Participant& b = bots_[cursor_rr_++ % bots_.size()];
        const double t = std::fmod(now / 1000.0, 10000.0);
        const size_t i = size_t(&b - bots_.data());
        b.x = float(50 + 45 * std::sin(t * (0.5 + 0.01 * double(i)) + double(i)));
        b.y = float(50 + 45 * std::cos(t * (0.3 + 0.013 * double(i)) + double(i)));
        std::string s = "{\"m\":\"m\",\"id\":\"" + b.id + "\",\"x\":\"";
        out::number_into(s, b.x, 2);
        s += "\",\"y\":\"";
        out::number_into(s, b.y, 2);
        s += "\"}";
        to_all(s);
      }
      // notes: every 200 ms each bot flushes its share, like real clients
      if (o_.nps > 0 && now >= next_notes_) {
        next_notes_ = now + 200;
        note_acc_ += o_.nps * 0.2;
        int total = int(note_acc_);
        note_acc_ -= total;
        const size_t per_bot = std::max<size_t>(1, size_t(total) / bots_.size() + 1);
        for (size_t bi = 0; total > 0; bi = (bi + 1) % bots_.size()) {
          std::string s = "{\"m\":\"n\",\"t\":" + std::to_string(int64_t(now)) + ",\"p\":\"" + bots_[bi].id + "\",\"n\":[";
          for (size_t j = 0; j < per_bot && total > 0; j++, total--) {
            const int key = int(rng_() % kNumKeys);
            const int d = int(rng_() % 180);
            s += j ? "," : "";
            s += "{\"n\":\"" + std::string(kKeyNames[size_t(key)]) + "\",\"v\":0." + std::to_string(rng_() % 9 + 1);
            if (d) s += ",\"d\":" + std::to_string(d);
            s += "},{\"n\":\"" + std::string(kKeyNames[size_t(key)]) + "\",\"d\":" + std::to_string(d + 15) + ",\"s\":1}";
            notes_generated_++;
          }
          s += "]}";
          to_all(s);
        }
      }
      // chat
      chat_acc_ += o_.chat_ps * dt / 1000.0;
      for (; chat_acc_ >= 1; chat_acc_ -= 1) {
        Participant& b = bots_[rng_() % bots_.size()];
        static const char* lines[] = {"hello", "nice playing!", "anyone here?", "こんにちは 🎹",
                                      "a somewhat longer message to exercise wrapping in the chat panel of the client, which should wrap onto multiple lines without trouble",
                                      "lol", "♪♫♪", "brb",
                                      "**wow** that was *so* good ||the ending|| ~~meh~~ `C major`",
                                      "check https://example.com/song?id=1 and __this__ one ***too***"};
        std::string a = "{\"m\":\"a\",\"id\":\"" + std::to_string(++chat_id_) + "\",\"t\":" +
                        std::to_string(int64_t(now)) + ",\"a\":";
        if (g_custom_ids && rng_() % 3 == 0)  // mention another bot by its custom id
          out::escape_into(a, "hey @" + bots_[rng_() % bots_.size()].id + " nice one");
        else
          out::escape_into(a, lines[rng_() % (sizeof lines / sizeof *lines)]);
        a += ",\"p\":" + participant_json(b) + "}";
        if (o_.admin && bots_.size() > 1 && rng_() % 3 == 0) {
          // every third line a DM between two bots: only admins see those (mppnet's canSeeDm)
          Participant& r = bots_[(&b - bots_.data() + 1 + rng_() % (bots_.size() - 1)) % bots_.size()];
          std::string d = "{\"m\":\"dm\",\"id\":\"" + std::to_string(chat_id_) + "\",\"t\":" +
                          std::to_string(int64_t(now)) + ",\"a\":";
          out::escape_into(d, "psst, wanna duet?");
          d += ",\"sender\":" + participant_json(b) + ",\"recipient\":" + participant_json(r) + "}";
          a = std::move(d);
        }
        add_history(rooms_[o_.bot_room], a);
        to_all(a);
      }
      // churn: a bot leaves and a new one joins
      churn_acc_ += o_.churn_ps * dt / 1000.0;
      for (; churn_acc_ >= 1; churn_acc_ -= 1) {
        size_t i = rng_() % bots_.size();
        to_all("{\"m\":\"bye\",\"p\":\"" + bots_[i].id + "\"}");
        bots_[i] = make_bot(int(++churn_id_ + 100000));
        to_all("{\"m\":\"p\"," + participant_json(bots_[i]).substr(1));
      }
      // renames / recolors (invalidate the client's text caches)
      rename_acc_ += o_.rename_ps * dt / 1000.0;
      for (; rename_acc_ >= 1; rename_acc_ -= 1) {
        Participant& b = bots_[rng_() % bots_.size()];
        b.name = "Renamed " + std::to_string(++rename_id_);
        char c[8];
        std::snprintf(c, sizeof c, "#%06x", unsigned(rng_() & 0xFFFFFF));
        b.color = c;
        to_all("{\"m\":\"p\"," + participant_json(b).substr(1));
      }
    }
    flush_pending();
    for (auto& [fd, c] : conns_) flush(*c);
    // close drained, closing connections
    std::vector<int> dead;
    for (auto& [fd, c] : conns_)
      if (c->closing && c->wbuf.empty()) dead.push_back(fd);
    for (int fd : dead) close_conn(fd);
  }

  void report(bool final) {
    size_t backlog = 0;
    for (auto& [fd, c] : conns_) backlog += c->wbuf.size() - c->woff;
    if (!o_.quiet || final)
      std::fprintf(stderr,
                   "%s clients=%zu frames_out=%llu (%.1f MiB) frames_in=%llu msgs_in=%llu notes_gen=%llu "
                   "notes_relayed=%llu backlog=%zu KiB max_backlog=%zu KiB\n",
                   final ? "FINAL" : "stat", conns_.size(), (unsigned long long)frames_out_,
                   double(bytes_out_) / 1048576.0, (unsigned long long)frames_in_, (unsigned long long)msgs_in_,
                   (unsigned long long)notes_generated_, (unsigned long long)notes_relayed_, backlog >> 10,
                   max_backlog_ >> 10);
  }

  Opts o_;
  std::mt19937 rng_;
  int lfd_ = -1, ep_ = -1;
  std::map<int, std::unique_ptr<Conn>> conns_;
  std::map<std::string, Room> rooms_;
  std::vector<Participant> bots_;
  simdjson::dom::parser parser_;
  uint64_t next_id_ = 0, chat_id_ = 0, churn_id_ = 0, rename_id_ = 0;
  size_t cursor_rr_ = 0;
  double cursor_acc_ = 0, note_acc_ = 0, chat_acc_ = 0, churn_acc_ = 0, rename_acc_ = 0, next_notes_ = 0;
  uint64_t frames_out_ = 0, bytes_out_ = 0, frames_in_ = 0, bytes_in_ = 0, msgs_in_ = 0;
  uint64_t notes_generated_ = 0, notes_relayed_ = 0;
  size_t max_backlog_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  Opts o;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
    if (a == "--port") o.port = std::atoi(next().c_str());
    else if (a == "--bots") o.bots = std::atoi(next().c_str());
    else if (a == "--nps") o.nps = std::atof(next().c_str());
    else if (a == "--cursor-hz") o.cursor_hz = std::atof(next().c_str());
    else if (a == "--chat-ps") o.chat_ps = std::atof(next().c_str());
    else if (a == "--churn-ps") o.churn_ps = std::atof(next().c_str());
    else if (a == "--rename-ps") o.rename_ps = std::atof(next().c_str());
    else if (a == "--batch") o.batch = true;
    else if (a == "--send-b") o.send_b = true;
    else if (a == "--duration") o.duration = std::atof(next().c_str());
    else if (a == "--bot-room") o.bot_room = next();
    else if (a == "--rooms") o.rooms = std::atoi(next().c_str());
    else if (a == "--quiet") o.quiet = true;
    else if (a == "--admin") o.admin = true;
    else if (a == "--session-ids") g_session_ids = true;
    else if (a == "--room-notices") g_room_notices = true;
    else if (a == "--same-account") g_same_account = true;
    else if (a == "--custom-ids") g_custom_ids = true;
    else if (a == "--hats") g_hats = true;
    else if (a == "--afk") g_afk = true;
    else if (a == "--notify-target") o.notify_target = next();
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  signal(SIGINT, [](int) { g_stop = 1; });
  signal(SIGTERM, [](int) { g_stop = 1; });
  return Server(o).run();
}
