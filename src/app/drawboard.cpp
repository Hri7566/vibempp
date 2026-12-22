#include "app/drawboard.h"

#include <algorithm>
#include <cmath>
#include <random>

namespace mpp::drawboard {
namespace {

// ---- reading ---------------------------------------------------------------
struct Reader {
  std::string_view b;
  size_t i = 0;
  bool ok = true;
  bool more() const { return i < b.size(); }
  uint8_t u8() {
    if (i >= b.size()) return ok = false, 0;
    return uint8_t(b[i++]);
  }
  uint16_t u16() {
    const uint16_t lo = u8(), hi = u8();
    return uint16_t(lo | (hi << 8));
  }
  uint32_t u32() {
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) v |= uint32_t(u8()) << (8 * k);
    return v;
  }
  uint32_t uleb() {
    uint32_t v = 0;
    for (int shift = 0; ok; shift += 7) {
      const uint8_t c = u8();
      if (shift < 32) v |= uint32_t(c & 0x7f) << shift;
      if (!(c & 0x80)) break;
      if (shift > 35) ok = false;  // too long
    }
    return v;
  }
  void color(Style& s) {
    s.r = u8();
    s.g = u8();
    s.b = u8();
  }
  void transparency(Style& s) { s.alpha = float(u8()) / 255.f; }
};

float unit(uint16_t v) { return float(v) / 65535.f; }

// ---- writing ---------------------------------------------------------------
void put_u8(std::string& o, uint8_t v) { o.push_back(char(v)); }
void put_u16(std::string& o, uint16_t v) {
  put_u8(o, uint8_t(v));
  put_u8(o, uint8_t(v >> 8));
}
void put_u32(std::string& o, uint32_t v) {
  for (int k = 0; k < 4; k++) put_u8(o, uint8_t(v >> (8 * k)));
}
void put_uleb(std::string& o, uint32_t v) {
  while (v > 0x7f) {
    put_u8(o, uint8_t((v & 0x7f) | 0x80));
    v >>= 7;
  }
  put_u8(o, uint8_t(v));
}
uint16_t to_u16(float v) { return uint16_t(std::lround(std::clamp(v, 0.f, 1.f) * 65535.f)); }
void put_style(std::string& o, const Style& s, bool width) {
  put_u8(o, s.r);
  put_u8(o, s.g);
  put_u8(o, s.b);
  put_u8(o, uint8_t(std::floor(std::clamp(s.alpha, 0.f, 1.f) * 255.f)));
  if (width) put_uleb(o, s.width);
  put_uleb(o, s.life_ms);
  put_uleb(o, s.fade_ms);
}

// ---- geometry (0..1 coordinates, like the script) ---------------------------
float seg_dist(float px, float py, float x1, float y1, float x2, float y2) {
  const float vx = x2 - x1, vy = y2 - y1, wx = px - x1, wy = py - y1;
  const float d = vx * vx + vy * vy;
  const float t = d != 0 ? std::clamp((wx * vx + wy * vy) / d, 0.f, 1.f) : 0.f;
  const float dx = px - (x1 + t * vx), dy = py - (y1 + t * vy);
  return std::sqrt(dx * dx + dy * dy);
}
bool in_triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
  const float v0x = cx - ax, v0y = cy - ay, v1x = bx - ax, v1y = by - ay, v2x = px - ax, v2y = py - ay;
  const float d00 = v0x * v0x + v0y * v0y, d01 = v0x * v1x + v0y * v1y, d02 = v0x * v2x + v0y * v2y;
  const float d11 = v1x * v1x + v1y * v1y, d12 = v1x * v2x + v1y * v2y;
  const float den = d00 * d11 - d01 * d01;
  if (den == 0) return false;
  const float u = (d11 * d02 - d01 * d12) / den, v = (d00 * d12 - d01 * d02) / den;
  return u >= 0 && v >= 0 && u + v < 1;
}
float outline_dist(float x, float y, const std::vector<float>& p) {
  float m = INFINITY;
  const size_t n = p.size() / 2;
  for (size_t j = 0; j < n; j++) {
    const size_t k = (j + 1) % n;
    m = std::min(m, seg_dist(x, y, p[2 * j], p[2 * j + 1], p[2 * k], p[2 * k + 1]));
  }
  return m;
}

}  // namespace

float Shape::alpha_at(double now) const {
  const double age = now - t0;
  if (age < style.life_ms) return 1.f;
  if (age >= double(style.life_ms) + style.fade_ms) return -1.f;
  return float(1.0 - (age - style.life_ms) / std::max(1u, style.fade_ms));
}

uint32_t new_uuid() {
  static std::mt19937 rng{std::random_device{}()};
  uint32_t v = rng();
  return v ? v : 1;
}

// ---- base64 ----------------------------------------------------------------
std::string base64_decode(std::string_view s) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };
  std::string out;
  out.reserve(s.size() * 3 / 4);
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    if (c == '=') break;
    const int v = val(c);
    if (v < 0) continue;
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(char((acc >> bits) & 0xff));
    }
  }
  return out;
}

std::string base64_encode(std::string_view in) {
  static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
    out += {k[v >> 18], k[(v >> 12) & 63], k[(v >> 6) & 63], k[v & 63]};
  }
  if (i + 1 == in.size()) {
    const uint32_t v = uint8_t(in[i]) << 16;
    out += {k[v >> 18], k[(v >> 12) & 63], '=', '='};
  } else if (i + 2 == in.size()) {
    const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
    out += {k[v >> 18], k[(v >> 12) & 63], k[(v >> 6) & 63], '='};
  }
  return out;
}

// ---- decoding --------------------------------------------------------------
bool decode(std::string_view bytes, std::vector<Op>& out) {
  out.clear();
  Reader r{bytes};
  const uint32_t count = r.uleb();
  if (!r.ok || count > 100000) return false;
  std::vector<Op> ops;
  ops.reserve(std::min<uint32_t>(count, 4096));
  for (uint32_t n = 0; n < count && r.ok; n++) {
    Op op;
    op.type = r.u8();
    Shape& s = op.shape;
    auto pts = [&](int k) {
      for (int j = 0; j < k; j++) s.pts.push_back(unit(r.u16()));
    };
    switch (op.type) {
      case 0: break;
      case 1: {
        const uint32_t len = r.uleb();
        if (len > bytes.size()) return false;
        for (uint32_t j = 0; j < len && r.ok; j++) op.uuids.push_back(r.u32());
        break;
      }
      case 2:
        s.kind = Kind::Line;
        r.color(s.style), r.transparency(s.style);
        s.style.width = r.uleb(), s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        pts(4);
        s.uuid = r.u32();
        break;
      case 3:
        r.color(s.style), r.transparency(s.style);
        s.style.width = r.uleb(), s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        op.x = r.u16(), op.y = r.u16();
        break;
      case 4: {
        const uint32_t len = r.uleb();
        if (len > bytes.size()) return false;
        for (uint32_t j = 0; j < len && r.ok; j++) {
          Op::Point p;
          p.x = r.u16(), p.y = r.u16(), p.uuid = r.u32();
          op.chain.push_back(p);
        }
        break;
      }
      case 5:
        s.kind = Kind::Triangle;
        r.color(s.style), r.transparency(s.style);
        s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        pts(6);
        s.uuid = r.u32();
        break;
      case 6:
      case 7:
        s.kind = Kind::Ellipse;
        s.fill = op.type == 7;
        r.color(s.style), r.transparency(s.style);
        if (!s.fill) s.style.width = r.uleb();
        s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        pts(4);
        s.uuid = r.u32();
        break;
      case 8: {
        s.kind = Kind::Text;
        r.color(s.style), r.transparency(s.style);
        s.font_size = r.uleb(), s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        pts(2);
        s.rotation = unit(r.u16());
        const uint32_t len = r.uleb();
        if (len > bytes.size() - std::min(bytes.size(), r.i)) return false;
        s.text = std::string(bytes.substr(r.i, len));
        r.i += len;
        s.options = r.u8();
        s.uuid = r.u32();
        break;
      }
      case 9:
      case 10: {
        s.kind = Kind::Polygon;
        s.fill = op.type == 10;
        r.color(s.style), r.transparency(s.style);
        if (!s.fill) s.style.width = r.uleb();
        s.style.life_ms = r.uleb(), s.style.fade_ms = r.uleb();
        const uint32_t len = r.uleb();
        if (len > bytes.size()) return false;
        pts(int(len) * 2);
        s.uuid = r.u32();
        break;
      }
      default: return false;  // like the script: an unknown op drops the whole payload
    }
    if (!r.ok) return false;
    ops.push_back(std::move(op));
  }
  if (!r.ok) return false;
  // delays: one per op where present, each after the previous
  double t = 0;
  for (auto& op : ops) {
    if (r.more()) {
      const uint32_t d = r.uleb();
      if (r.ok) t += d;
    }
    op.delay = t;
  }
  out = std::move(ops);
  return true;
}

// ---- encoding --------------------------------------------------------------
void Encoder::clear_user(double t) { ops_.push_back({0, std::string(1, '\0'), {}, {}, t}); }
void Encoder::clear_shapes(const std::vector<uint32_t>& uuids, double t) {
  if (uuids.empty()) return;
  if (!ops_.empty() && ops_.back().type == 1) {
    for (uint32_t u : uuids)
      if (std::find(ops_.back().uuids.begin(), ops_.back().uuids.end(), u) == ops_.back().uuids.end())
        ops_.back().uuids.push_back(u);
    return;
  }
  ops_.push_back({1, {}, uuids, {}, t});
}
void Encoder::line(const Style& s, float x1, float y1, float x2, float y2, uint32_t uuid, double t) {
  std::string o;
  put_u8(o, 2);
  put_style(o, s, true);
  for (float v : {x1, y1, x2, y2}) put_u16(o, to_u16(v));
  put_u32(o, uuid);
  ops_.push_back({2, std::move(o), {}, {}, t});
}
void Encoder::start_chain(const Style& s, float x, float y, double t) {
  std::string o;
  put_u8(o, 3);
  put_style(o, s, true);
  put_u16(o, to_u16(x));
  put_u16(o, to_u16(y));
  ops_.push_back({3, std::move(o), {}, {}, t});
}
void Encoder::continue_chain(float x, float y, uint32_t uuid, double t) {
  const Op::Point p{to_u16(x), to_u16(y), uuid};
  if (!ops_.empty() && ops_.back().type == 4) {
    ops_.back().pts.push_back(p);
    return;
  }
  ops_.push_back({4, {}, {}, {p}, t});
}
std::string Encoder::take() {
  std::string o;
  put_uleb(o, uint32_t(ops_.size()));
  for (const auto& op : ops_) {
    if (op.type == 1) {
      put_u8(o, 1);
      put_uleb(o, uint32_t(op.uuids.size()));
      for (uint32_t u : op.uuids) put_u32(o, u);
    } else if (op.type == 4) {
      put_u8(o, 4);
      put_uleb(o, uint32_t(op.pts.size()));
      for (const auto& p : op.pts) {
        put_u16(o, p.x);
        put_u16(o, p.y);
        put_u32(o, p.uuid);
      }
    } else {
      o += op.bytes;
    }
  }
  for (size_t k = 0; k < ops_.size(); k++)
    put_uleb(o, k == 0 ? 0 : uint32_t(std::max(0.0, std::floor(ops_[k].t - ops_[k - 1].t))));
  ops_.clear();
  return o;
}

// ---- the board ---------------------------------------------------------------
void Board::apply(const Op& op, const std::string& owner, bool bot, double now) {
  auto push = [&](Shape s) {
    s.owner = owner;
    s.bot = bot;
    s.t0 = now;
    shapes_.push_back(std::move(s));
  };
  switch (op.type) {
    case 0: clear_owner(owner); break;
    case 1:
      std::erase_if(shapes_, [&](const Shape& s) {
        return std::find(op.uuids.begin(), op.uuids.end(), s.uuid) != op.uuids.end();
      });
      break;
    case 2:
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10: push(op.shape); break;
    case 3:
      if (!owner.empty()) chains_[owner] = {op.shape.style, op.x, op.y};
      break;
    case 4: {
      if (owner.empty()) break;
      auto it = chains_.find(owner);
      for (const auto& p : op.chain) {
        if (it == chains_.end()) {  // no start: the first point starts it, in the script's defaults
          it = chains_.emplace(owner, Chain{Style{}, p.x, p.y}).first;
          continue;
        }
        Shape s;
        s.kind = Kind::Line;
        s.style = it->second.style;
        s.pts = {unit(it->second.x), unit(it->second.y), unit(p.x), unit(p.y)};
        s.uuid = p.uuid;
        push(std::move(s));
        it->second.x = p.x;
        it->second.y = p.y;
      }
      break;
    }
    default: break;
  }
}

void Board::clear_owner(const std::string& owner) {
  std::erase_if(shapes_, [&](const Shape& s) { return s.owner == owner; });
  chains_.erase(owner);
}

void Board::prune(double now) {
  std::erase_if(shapes_, [&](const Shape& s) { return s.alpha_at(now) < 0; });
}

std::vector<uint32_t> Board::erase(float x, float y, float radius,
                                   const std::function<bool(const Shape&, float, float, float)>& text_hit) {
  std::vector<uint32_t> removed;
  std::erase_if(shapes_, [&](const Shape& s) {
    const auto& p = s.pts;
    bool hit = false;
    switch (s.kind) {
      case Kind::Line:
        hit = p.size() >= 4 && seg_dist(x, y, p[0], p[1], p[2], p[3]) <= radius;
        break;
      case Kind::Triangle:
        hit = p.size() >= 6 && (in_triangle(x, y, p[0], p[1], p[2], p[3], p[4], p[5]) || outline_dist(x, y, p) <= radius);
        break;
      case Kind::Ellipse: {
        if (p.size() < 4 || p[2] <= 0 || p[3] <= 0) break;
        const float vx = (x - p[0]) / p[2], vy = (y - p[1]) / p[3];
        const float norm = std::sqrt(vx * vx + vy * vy);
        hit = (s.fill && norm <= 1) || std::fabs(norm - 1) * std::max(p[2], p[3]) <= radius;
        break;
      }
      case Kind::Text: hit = text_hit && text_hit(s, x, y, radius); break;
      case Kind::Polygon: {
        if (p.size() < 6) break;
        if (s.fill)
          for (size_t j = 2; j + 3 < p.size() && !hit; j += 2)
            hit = in_triangle(x, y, p[0], p[1], p[j], p[j + 1], p[j + 2], p[j + 3]);
        hit = hit || outline_dist(x, y, p) <= radius;
        break;
      }
    }
    if (hit && s.uuid && std::find(removed.begin(), removed.end(), s.uuid) == removed.end()) removed.push_back(s.uuid);
    return hit;
  });
  return removed;
}

}  // namespace mpp::drawboard
