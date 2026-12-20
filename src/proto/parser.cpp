#include "proto/parser.h"

#include <simdjson.h>

#include <charconv>
#include <cmath>
#include <cstring>

#include "proto/notes.h"

namespace mpp {

using namespace simdjson;

namespace {

// Lenient number: JSON number, or a numeric string (MPP sends x/y as strings).
// Non-finite values fall back to `def` so NaN/inf never reach the client.
double num_raw(dom::element e, double def);
double num(dom::element e, double def) {
  const double v = num_raw(e, def);
  return std::isfinite(v) ? v : def;
}
double num_raw(dom::element e, double def) {
  switch (e.type()) {
    case dom::element_type::INT64: return double(int64_t(e));
    case dom::element_type::UINT64: return double(uint64_t(e));
    case dom::element_type::DOUBLE: return double(e);
    case dom::element_type::BOOL: return bool(e) ? 1 : 0;
    case dom::element_type::STRING: {
      std::string_view s = e;
      double v = def;
      auto* b = s.data();
      while (b < s.data() + s.size() && *b == ' ') b++;
      auto r = std::from_chars(b, s.data() + s.size(), v);
      return r.ec == std::errc() ? v : def;
    }
    default: return def;
  }
}

double num(dom::object o, std::string_view k, double def) {
  dom::element e;
  if (o.at_key(k).get(e)) return def;
  return num(e, def);
}

// Server-controlled numbers are clamped before narrowing: casting an
// out-of-range double to int/float is undefined behaviour.
int clamp_int(double v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : int(v); }
float clamp_f(double v, float lim = 1e6f) { return float(v < -lim ? -lim : v > lim ? lim : v); }

bool flag(dom::object o, std::string_view k, bool def) {
  dom::element e;
  if (o.at_key(k).get(e)) return def;
  switch (e.type()) {
    case dom::element_type::BOOL: return bool(e);
    case dom::element_type::STRING: {
      std::string_view s = e;
      return s == "true" ? true : s == "false" ? false : def;
    }
    case dom::element_type::NULL_VALUE: return def;
    default: return num(e, 0) != 0;
  }
}

bool str(dom::object o, std::string_view k, std::string& out) {
  std::string_view sv;
  if (o.at_key(k).get_string().get(sv)) return false;
  out.assign(sv.data(), sv.size());
  return true;
}

std::string_view sv_or(dom::object o, std::string_view k, std::string_view def = {}) {
  std::string_view sv;
  if (o.at_key(k).get_string().get(sv)) return def;
  return sv;
}

void read_participant(dom::object o, ParticipantInfo& p) {
  str(o, "_id", p.user_id);
  if (!str(o, "id", p.id)) p.id = p.user_id;
  p.has_name = str(o, "name", p.name);
  p.has_color = str(o, "color", p.color);
  dom::element ex, ey;
  if (!o.at_key("x").get(ex) && !o.at_key("y").get(ey)) {
    p.has_xy = true;
    p.x = clamp_f(num(ex, 200));
    p.y = clamp_f(num(ey, 100));
  }
  dom::object tag;
  if (!o.at_key("tag").get_object().get(tag)) {
    p.has_tag = true;
    str(tag, "text", p.tag.text);
    str(tag, "color", p.tag.color);
  }
  p.afk = flag(o, "afk", false);
  p.vanished = flag(o, "vanished", false);
}

void read_settings(dom::object o, ChannelSettings& s) {
  s.visible = flag(o, "visible", true);
  s.chat = flag(o, "chat", true);
  s.crownsolo = flag(o, "crownsolo", false);
  s.no_cussing = flag(o, "no cussing", false);
  s.lyrical_notes = flag(o, "lyrical notes", false);
  s.lobby = flag(o, "lobby", false);
  s.noindex = flag(o, "noindex", false);
  s.allow_bots = flag(o, "allowBots", true);
  dom::element lim;
  if (!o.at_key("limit").get(lim)) {
    s.limit = clamp_int(num(lim, 50), 0, 1 << 20);
    s.has_limit = true;
  }
  str(o, "color", s.color);
  str(o, "color2", s.color2);
  str(o, "owner_id", s.owner_id);
}

void read_channel(dom::object o, ChannelInfo& c) {
  if (!str(o, "_id", c.id)) str(o, "id", c.id);
  c.count = clamp_int(num(o, "count", 0), 0, 1 << 30);
  c.banned = flag(o, "banned", false);
  dom::object s;
  if (!o.at_key("settings").get_object().get(s)) read_settings(s, c.settings);
  dom::object cr;
  if (!o.at_key("crown").get_object().get(cr)) {
    c.crown.present = true;
    str(cr, "participantId", c.crown.participant_id);
    str(cr, "userId", c.crown.user_id);
    c.crown.time = num(cr, "time", 0);
    dom::object pos;
    if (!cr.at_key("startPos").get_object().get(pos)) {
      c.crown.start_x = clamp_f(num(pos, "x", 0));
      c.crown.start_y = clamp_f(num(pos, "y", 0));
    }
    if (!cr.at_key("endPos").get_object().get(pos)) {
      c.crown.end_x = clamp_f(num(pos, "x", 0));
      c.crown.end_y = clamp_f(num(pos, "y", 0));
    }
  }
}

bool read_chat(dom::object o, ChatMessage& c) {
  std::string_view m = sv_or(o, "m", "a");
  c.dm = m == "dm";
  if (!str(o, "a", c.text)) return false;
  str(o, "id", c.id);
  str(o, "r", c.reply_to);
  c.t = num(o, "t", 0);
  dom::object p;
  if (c.dm) {
    if (!o.at_key("sender").get_object().get(p)) read_participant(p, c.p);
    if (!o.at_key("recipient").get_object().get(p)) read_participant(p, c.recipient);
  } else if (!o.at_key("p").get_object().get(p)) {
    read_participant(p, c.p);
  }
  return true;
}

}  // namespace

struct Parser::Impl {
  dom::parser parser;
  std::string padded;  // reusable padded copy of the input
};

Parser::Parser() : impl_(std::make_unique<Impl>()) {}
Parser::~Parser() = default;

bool Parser::parse(std::string_view json, std::vector<ServerMsg>& out) {
  auto& pd = impl_->padded;
  if (pd.capacity() < json.size() + SIMDJSON_PADDING) pd.reserve((json.size() + SIMDJSON_PADDING) * 2);
  pd.assign(json.data(), json.size());
  dom::element root;
  if (impl_->parser.parse(pd.data(), pd.size(), false).get(root)) return false;
  dom::array arr;
  if (root.get_array().get(arr)) return false;

  for (dom::element item : arr) {
    dom::object o;
    if (item.get_object().get(o)) continue;
    std::string_view m;
    if (o.at_key("m").get_string().get(m)) continue;

    if (m == "n") {
      MsgNotes msg;
      msg.t = num(o, "t", 0);
      str(o, "p", msg.p);
      dom::array notes;
      if (!o.at_key("n").get_array().get(notes)) {
        msg.n.reserve(notes.size());
        for (dom::element ne : notes) {
          dom::object no;
          if (ne.get_object().get(no)) continue;
          int key = note_index(sv_or(no, "n"));
          if (key < 0) continue;
          NoteEvent ev{uint8_t(key), false, 0.5f, clamp_f(num(no, "d", 0))};
          dom::element se;
          if (!no.at_key("s").get(se) && num(se, 0) != 0) ev.stop = true;
          else {
            double v = num(no, "v", 0.5);
            ev.vel = float(v < 0 ? 0 : v > 1 ? 1 : v);
          }
          msg.n.push_back(ev);
        }
      }
      out.emplace_back(std::move(msg));
    } else if (m == "m") {
      MsgMouse msg;
      str(o, "id", msg.id);
      msg.x = clamp_f(num(o, "x", 0));
      msg.y = clamp_f(num(o, "y", 0));
      out.emplace_back(std::move(msg));
    } else if (m == "a" || m == "dm") {
      MsgChat msg;
      if (read_chat(o, msg.msg)) out.emplace_back(std::move(msg));
    } else if (m == "p") {
      MsgP msg;
      read_participant(o, msg.p);
      if (!msg.p.id.empty()) out.emplace_back(std::move(msg));
    } else if (m == "bye") {
      MsgBye msg;
      str(o, "p", msg.p);
      out.emplace_back(std::move(msg));
    } else if (m == "t") {
      MsgTime msg;
      msg.t = num(o, "t", 0);
      dom::element e;
      if (!o.at_key("e").get(e)) {
        msg.e = num(e, 0);
        msg.has_e = true;
      }
      out.emplace_back(msg);
    } else if (m == "ch") {
      MsgCh msg;
      dom::object ch;
      if (!o.at_key("ch").get_object().get(ch)) read_channel(ch, msg.ch);
      str(o, "p", msg.p);
      dom::array ppl;
      if (!o.at_key("ppl").get_array().get(ppl)) {
        msg.ppl.reserve(ppl.size());
        for (dom::element pe : ppl) {
          dom::object po;
          if (pe.get_object().get(po)) continue;
          ParticipantInfo pi;
          read_participant(po, pi);
          if (!pi.id.empty()) msg.ppl.push_back(std::move(pi));
        }
      }
      out.emplace_back(std::move(msg));
    } else if (m == "c") {
      MsgChatHistory msg;
      dom::array c;
      if (!o.at_key("c").get_array().get(c)) {
        for (dom::element ce : c) {
          dom::object co;
          if (ce.get_object().get(co)) continue;
          ChatMessage cm;
          if (read_chat(co, cm)) msg.c.push_back(std::move(cm));
        }
      }
      out.emplace_back(std::move(msg));
    } else if (m == "hi") {
      MsgHi msg;
      msg.t = num(o, "t", 0);
      dom::object u;
      if (!o.at_key("u").get_object().get(u)) read_participant(u, msg.user);
      str(o, "token", msg.token);
      str(o, "motd", msg.motd);
      dom::object perms;
      if (!o.at_key("permissions").get_object().get(perms))
        for (auto [k, v] : perms)
          if (v.is_bool() && bool(v)) msg.permissions.emplace_back(k);
      out.emplace_back(std::move(msg));
    } else if (m == "ls") {
      MsgLs msg;
      msg.complete = flag(o, "c", false);
      dom::array u;
      if (!o.at_key("u").get_array().get(u)) {
        msg.u.reserve(u.size());
        for (dom::element ce : u) {
          dom::object co;
          if (ce.get_object().get(co)) continue;
          ChannelInfo ci;
          read_channel(co, ci);
          msg.u.push_back(std::move(ci));
        }
      }
      out.emplace_back(std::move(msg));
    } else if (m == "nq") {
      MsgNq msg;
      msg.allowance = clamp_int(num(o, "allowance", 0), 0, 100'000'000);
      msg.max = clamp_int(num(o, "max", 0), 0, 300'000'000);
      msg.max_hist_len = clamp_int(num(o, "maxHistLen", 0), 0, 1000);
      out.emplace_back(msg);
    } else if (m == "notification") {
      MsgNotification msg;
      str(o, "id", msg.id);
      str(o, "title", msg.title);
      if (!str(o, "text", msg.text)) {
        std::string_view html = sv_or(o, "html");
        msg.text = strip_html(html);
      }
      str(o, "class", msg.cls);
      str(o, "target", msg.target);
      msg.duration = num(o, "duration", 30000);
      out.emplace_back(std::move(msg));
    } else if (m == "b") {
      MsgBotChallenge msg;
      str(o, "code", msg.code);
      out.emplace_back(std::move(msg));
    } else if (m == "custom") {
      MsgCustom msg;
      str(o, "p", msg.p);
      dom::element d;
      if (!o.at_key("data").get(d)) msg.data_json = simdjson::minify(d);
      out.emplace_back(std::move(msg));
    } else {
      out.emplace_back(MsgUnknown{std::string(m)});
    }
  }
  return true;
}

std::string Parser::strip_html(std::string_view h) {
  std::string out;
  out.reserve(h.size());
  bool in_tag = false;
  for (size_t i = 0; i < h.size(); i++) {
    char c = h[i];
    if (in_tag) {
      if (c == '>') in_tag = false;
      continue;
    }
    if (c == '<') {
      // <br> -> space so words don't glue together
      if (h.substr(i, 3) == "<br" || h.substr(i, 3) == "<p>" || h.substr(i, 4) == "</p>" ||
          h.substr(i, 4) == "<div")
        if (!out.empty() && out.back() != ' ') out += ' ';
      in_tag = true;
      continue;
    }
    if (c == '&') {
      static constexpr std::pair<std::string_view, char> ents[] = {
          {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&nbsp;", ' '}};
      bool hit = false;
      for (auto [e, ch] : ents)
        if (h.substr(i, e.size()) == e) {
          out += ch;
          i += e.size() - 1;
          hit = true;
          break;
        }
      if (hit) continue;
    }
    out += c;
  }
  return out;
}

}  // namespace mpp
