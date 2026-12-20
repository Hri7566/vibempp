#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace mpp {

struct Rgba {
  uint8_t r = 0x77, g = 0x77, b = 0x77, a = 255;
  bool operator==(const Rgba&) const = default;
};

inline int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Accepts "#rgb" and "#rrggbb" (leading '#' optional). Returns false on junk.
inline bool parse_hex_color(std::string_view s, Rgba& out) {
  if (!s.empty() && s[0] == '#') s.remove_prefix(1);
  int v[6];
  if (s.size() == 3) {
    for (int i = 0; i < 3; i++)
      if ((v[i] = hexval(s[i])) < 0) return false;
    out = {uint8_t(v[0] * 17), uint8_t(v[1] * 17), uint8_t(v[2] * 17), 255};
    return true;
  }
  if (s.size() == 6) {
    for (int i = 0; i < 6; i++)
      if ((v[i] = hexval(s[i])) < 0) return false;
    out = {uint8_t(v[0] * 16 + v[1]), uint8_t(v[2] * 16 + v[3]), uint8_t(v[4] * 16 + v[5]), 255};
    return true;
  }
  return false;
}

inline Rgba hex_or(std::string_view s, Rgba fallback) {
  Rgba c;
  return parse_hex_color(s, c) ? c : fallback;
}

inline std::string to_hex(Rgba c) {
  char buf[8];
  std::snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
  return buf;
}

inline Rgba shade(Rgba c, float f) {  // f<1 darker, f>1 lighter
  auto ch = [f](uint8_t v) {
    float x = v * f;
    return uint8_t(x > 255 ? 255 : (x < 0 ? 0 : x));
  };
  return {ch(c.r), ch(c.g), ch(c.b), c.a};
}

inline float luminance(Rgba c) { return (0.299f * c.r + 0.587f * c.g + 0.114f * c.b) / 255.f; }

}  // namespace mpp
