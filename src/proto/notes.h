#pragma once
// MPP key names: "a-1" (A0) .. "c7" (C8); 88 keys, index 0..87.
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace mpp {

constexpr int kNumKeys = 88;

#define MPP_OCT(o) "c" #o, "cs" #o, "d" #o, "ds" #o, "e" #o, "f" #o, "fs" #o, "g" #o, "gs" #o, "a" #o, "as" #o, "b" #o
inline constexpr std::array<std::string_view, kNumKeys> kKeyNames = {
    "a-1", "as-1", "b-1", MPP_OCT(0), MPP_OCT(1), MPP_OCT(2), MPP_OCT(3),
    MPP_OCT(4), MPP_OCT(5), MPP_OCT(6), "c7"};
#undef MPP_OCT

// Returns key index or -1. Branchy but allocation-free; hot path for note msgs.
inline int note_index(std::string_view s) {
  if (s.size() < 2 || s.size() > 4) return -1;
  int semi;
  switch (s[0]) {
    case 'c': semi = 0; break;
    case 'd': semi = 2; break;
    case 'e': semi = 4; break;
    case 'f': semi = 5; break;
    case 'g': semi = 7; break;
    case 'a': semi = 9; break;
    case 'b': semi = 11; break;
    default: return -1;
  }
  size_t i = 1;
  if (s[i] == 's') {
    semi++;
    i++;
  }
  if (i >= s.size()) return -1;
  int oct;
  if (s[i] == '-') {
    if (i + 2 != s.size() || s[i + 1] != '1') return -1;
    oct = -1;
  } else {
    if (i + 1 != s.size() || s[i] < '0' || s[i] > '9') return -1;
    oct = s[i] - '0';
  }
  int idx = (oct + 1) * 12 + semi - 9;
  if (idx < 0 || idx >= kNumKeys) return -1;
  // reject spellings that are not real MPP keys (e.g. "es", "bs")
  if (kKeyNames[idx] != s) return -1;
  return idx;
}

inline bool is_black_key(int idx) {
  int semi = (idx + 9) % 12;
  return semi == 1 || semi == 3 || semi == 6 || semi == 8 || semi == 10;
}

inline float key_frequency(int idx) { return 27.5f * std::exp2(idx / 12.f); }  // A0 = 27.5 Hz

}  // namespace mpp
