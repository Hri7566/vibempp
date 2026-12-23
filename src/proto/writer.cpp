#include "proto/writer.h"

#include <charconv>
#include <cmath>

#include "proto/notes.h"

namespace mpp::out {

void escape_into(std::string& o, std::string_view s) {
  static constexpr char hex[] = "0123456789abcdef";
  o.reserve(o.size() + s.size() + 2);
  o += '"';
  size_t run = 0;  // start of the pending clean run
  for (size_t i = 0; i < s.size(); i++) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= 0x20 && c != '"' && c != '\\') continue;
    o.append(s.data() + run, i - run);
    run = i + 1;
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      case '\b': o += "\\b"; break;
      case '\f': o += "\\f"; break;
      default:
        o += "\\u00";
        o += hex[c >> 4];
        o += hex[c & 15];
    }
  }
  o.append(s.data() + run, s.size() - run);
  o += '"';
}

void number_into(std::string& o, double v, int max_decimals) {
  if (!std::isfinite(v)) v = 0;
  char buf[64];
  std::to_chars_result r;
  if (v == std::floor(v) && std::fabs(v) < 9e15) {
    r = std::to_chars(buf, buf + sizeof buf, int64_t(v));
  } else {
    r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed, max_decimals);
    char* e = r.ptr;
    while (e > buf && e[-1] == '0') e--;
    if (e > buf && e[-1] == '.') e--;
    r.ptr = e;
  }
  o.append(buf, r.ptr);
}

namespace {
struct Obj {
  std::string s;
  bool first = true;
  explicit Obj(std::string_view m) {
    s.reserve(64);
    s += "[{\"m\":";
    escape_into(s, m);
    first = false;
  }
  Obj& key(std::string_view k) {
    if (!first) s += ',';
    first = false;
    escape_into(s, k);
    s += ':';
    return *this;
  }
  Obj& str(std::string_view k, std::string_view v) {
    key(k);
    escape_into(s, v);
    return *this;
  }
  Obj& num(std::string_view k, double v, int dec = 3) {
    key(k);
    number_into(s, v, dec);
    return *this;
  }
  Obj& boolean(std::string_view k, bool v) {
    key(k);
    s += v ? "true" : "false";
    return *this;
  }
  std::string done() {
    s += "}]";
    return std::move(s);
  }
};

void settings_into(std::string& s, const ChannelSettings& st) {
  s += "{\"visible\":";
  s += st.visible ? "true" : "false";
  s += ",\"chat\":";
  s += st.chat ? "true" : "false";
  s += ",\"crownsolo\":";
  s += st.crownsolo ? "true" : "false";
  s += ",\"no cussing\":";
  s += st.no_cussing ? "true" : "false";
  s += ",\"noindex\":";
  s += st.noindex ? "true" : "false";
  s += ",\"allowBots\":";
  s += st.allow_bots ? "true" : "false";
  if (!st.color.empty()) {
    s += ",\"color\":";
    escape_into(s, st.color);
  }
  if (!st.color2.empty()) {
    s += ",\"color2\":";
    escape_into(s, st.color2);
  }
  if (st.has_limit) {
    s += ",\"limit\":";
    number_into(s, st.limit);
  }
  s += '}';
}
}  // namespace

std::string hi(std::string_view token, std::string_view code) {
  Obj o("hi");
  if (!token.empty()) o.str("token", token);
  if (!code.empty()) o.str("code", code);
  return o.done();
}

std::string hi_discord(std::string_view code) {
  Obj o("hi");
  o.key("login");
  o.s += "{\"type\":\"discord\",\"code\":";
  escape_into(o.s, code);
  o.s += '}';
  return o.done();
}

std::string custom(std::string_view data_json, std::string_view target_id) {
  Obj o("custom");
  o.key("data");
  o.s += data_json;
  o.key("target");
  if (target_id.empty()) {
    o.s += "{\"mode\":\"subscribed\"}";
  } else {
    o.s += "{\"mode\":\"id\",\"id\":";
    escape_into(o.s, target_id);
    o.s += '}';
  }
  return o.done();
}

std::string ch(std::string_view id, const ChannelSettings* set) {
  Obj o("ch");
  o.str("_id", id);
  if (set) {
    o.key("set");
    settings_into(o.s, *set);
  }
  return o.done();
}

std::string chset(const ChannelSettings& st) {
  Obj o("chset");
  o.key("set");
  settings_into(o.s, st);
  return o.done();
}

std::string chat(std::string_view message, std::string_view reply_to) {
  Obj o("a");
  o.str("message", message);
  if (!reply_to.empty()) o.str("reply_to", reply_to);
  return o.done();
}

std::string dm(std::string_view message, std::string_view user_id, std::string_view reply_to) {
  Obj o("dm");
  o.str("message", message).str("_id", user_id);
  if (!reply_to.empty()) o.str("reply_to", reply_to);
  return o.done();
}

std::string mouse(float x, float y) { return Obj("m").num("x", x, 2).num("y", y, 2).done(); }

std::string notes(double t, const OutNote* n, size_t count) {
  Obj o("n");
  o.num("t", std::round(t));
  o.key("n");
  o.s.reserve(o.s.size() + count * 24 + 4);
  o.s += '[';
  for (size_t i = 0; i < count; i++) {
    if (i) o.s += ',';
    o.s += "{\"n\":\"";
    o.s += kKeyNames[n[i].key];
    o.s += '"';
    if (n[i].delay_ms > 0) {
      o.s += ",\"d\":";
      number_into(o.s, n[i].delay_ms);
    }
    if (n[i].stop) {
      o.s += ",\"s\":1";
    } else {
      o.s += ",\"v\":";
      number_into(o.s, n[i].vel, 3);
    }
    o.s += '}';
  }
  o.s += ']';
  return o.done();
}

std::string userset(std::string_view name, std::string_view color) {
  Obj o("userset");
  o.key("set");
  o.s += '{';
  bool any = false;
  if (!name.empty()) {
    o.s += "\"name\":";
    escape_into(o.s, name);
    any = true;
  }
  if (!color.empty()) {
    if (any) o.s += ',';
    o.s += "\"color\":";
    escape_into(o.s, color);
  }
  o.s += '}';
  return o.done();
}

std::string chown(std::string_view id) {
  Obj o("chown");
  if (!id.empty()) o.str("id", id);
  return o.done();
}

std::string kickban(std::string_view user_id, int64_t ms) {
  return Obj("kickban").str("_id", user_id).num("ms", double(ms)).done();
}
std::string ch_visible(std::string_view id, bool visible) {
  Obj o("ch");
  o.str("_id", id);
  o.key("set");
  o.s += visible ? "{\"visible\":true}" : "{\"visible\":false}";
  return o.done();
}
std::string vanish(bool on) { return Obj("v").boolean("vanish", on).done(); }
std::string setname(std::string_view user_id, std::string_view name) {
  return Obj("setname").str("_id", user_id).str("name", name).done();
}
std::string setcolor(std::string_view user_id, std::string_view color) {
  return Obj("setcolor").str("_id", user_id).str("color", color).done();
}
std::string siteban(std::string_view user_id, int64_t duration_ms, std::string_view reason, std::string_view note) {
  Obj o("siteban");
  o.str("id", user_id);
  if (duration_ms < 0) o.boolean("permanent", true);
  else o.num("duration", double(duration_ms));
  o.str("reason", reason);
  if (!note.empty()) o.str("note", note);
  return o.done();
}
std::string unban(std::string_view user_id) { return Obj("unban").str("_id", user_id).done(); }
std::string ping(double e) { return Obj("t").num("e", std::round(e)).done(); }
std::string simple(std::string_view m) { return Obj(m).done(); }

}  // namespace mpp::out
