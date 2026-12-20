#pragma once
// Single-line text editing state: a UTF-8 string plus caret and selection
// anchor (byte offsets, always on codepoint boundaries). No SDL dependency so
// it can be unit-tested.
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

namespace mpp {

inline bool utf8_cont(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

inline size_t utf8_prev(const std::string& s, size_t i) {
  if (i == 0) return 0;
  i = std::min(i, s.size()) - 1;
  while (i > 0 && utf8_cont(s[i])) i--;
  return i;
}

inline size_t utf8_next(const std::string& s, size_t i) {
  if (i >= s.size()) return s.size();
  i++;
  while (i < s.size() && utf8_cont(s[i])) i++;
  return i;
}

inline size_t utf8_count(std::string_view s) {
  size_t n = 0;
  for (char c : s) n += !utf8_cont(c);
  return n;
}

struct LineEdit {
  size_t caret = 0, anchor = 0;
  size_t max_bytes = 2048;

  size_t lo() const { return std::min(caret, anchor); }
  size_t hi() const { return std::max(caret, anchor); }
  bool has_selection() const { return caret != anchor; }

  // Keeps the offsets valid after the string changed underneath us.
  void clamp(const std::string& s) {
    auto fix = [&](size_t& i) {
      i = std::min(i, s.size());
      while (i > 0 && i < s.size() && utf8_cont(s[i])) i--;
    };
    fix(caret);
    fix(anchor);
  }
  void reset(const std::string& s) { caret = anchor = s.size(); }
  void select_all(const std::string& s) {
    anchor = 0;
    caret = s.size();
  }
  std::string selected(const std::string& s) const { return s.substr(lo(), hi() - lo()); }

  void erase_selection(std::string& s) {
    if (!has_selection()) return;
    s.erase(lo(), hi() - lo());
    caret = anchor = lo();
  }
  void insert(std::string& s, std::string_view t) {
    erase_selection(s);
    std::string clean;  // single line: newlines/tabs become spaces, other controls dropped
    for (char c : t) {
      if (c == '\n' || c == '\r' || c == '\t') clean += ' ';
      else if (static_cast<unsigned char>(c) >= 0x20) clean += c;
    }
    if (s.size() + clean.size() > max_bytes) {
      size_t room = max_bytes > s.size() ? max_bytes - s.size() : 0;
      while (room > 0 && room < clean.size() && utf8_cont(clean[room])) room--;
      clean.resize(std::min(room, clean.size()));
    }
    s.insert(caret, clean);
    caret = anchor = caret + clean.size();
  }

  static bool is_word(char c) { return utf8_cont(c) || static_cast<unsigned char>(c) >= 0x80 || std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
  size_t word_left(const std::string& s, size_t i) const {
    while (i > 0 && !is_word(s[i - 1])) i = utf8_prev(s, i);
    while (i > 0 && is_word(s[i - 1])) i = utf8_prev(s, i);
    return i;
  }
  size_t word_right(const std::string& s, size_t i) const {
    while (i < s.size() && !is_word(s[i])) i = utf8_next(s, i);
    while (i < s.size() && is_word(s[i])) i = utf8_next(s, i);
    return i;
  }

  // Caret movement; select=true extends the selection (Shift).
  void move_to(size_t i, bool select) {
    caret = i;
    if (!select) anchor = i;
  }
  void left(const std::string& s, bool word, bool select) {
    if (has_selection() && !select) return move_to(lo(), false);
    move_to(word ? word_left(s, caret) : utf8_prev(s, caret), select);
  }
  void right(const std::string& s, bool word, bool select) {
    if (has_selection() && !select) return move_to(hi(), false);
    move_to(word ? word_right(s, caret) : utf8_next(s, caret), select);
  }
  void backspace(std::string& s, bool word) {
    if (has_selection()) return erase_selection(s);
    anchor = word ? word_left(s, caret) : utf8_prev(s, caret);
    erase_selection(s);
  }
  void del(std::string& s, bool word) {
    if (has_selection()) return erase_selection(s);
    anchor = word ? word_right(s, caret) : utf8_next(s, caret);
    erase_selection(s);
  }
};

}  // namespace mpp
