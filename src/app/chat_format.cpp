#include "app/chat_format.h"

#include <cctype>

namespace mpp::chatfmt {
namespace {

struct Delim {
  std::string_view d;
  uint16_t style;
};
// Same order as the site's tokenizer alternation.
constexpr Delim kDelims[] = {
    {"||", kSpoiler}, {"```", kCode},  {"``", kCode},         {"`", kCode},
    {"***", kBold | kItalic}, {"**", kBold}, {"*", kItalic},
    {"___", kItalic | kUnderline}, {"__", kUnderline}, {"_", kItalic},
    {"~~", kStrike},
};

bool is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

bool blank(std::string_view s) {
  for (char c : s)
    if (!std::isspace(static_cast<unsigned char>(c))) return false;
  return true;
}

class Parser {
 public:
  Parser(std::vector<Span>& out, const KnownId& known) : out_(out), known_(known) {}

  void run(std::string_view s, uint16_t style, int spoiler) {
    size_t i = 0, plain = 0;
    while (i < s.size()) {
      const bool esc = s[i] == '\\';
      const size_t j = esc ? i + 1 : i;
      size_t end = 0, c0 = 0, c1 = 0;
      const Delim* hit = nullptr;
      for (const Delim& d : kDelims)
        if (match(s, j, d, c0, c1, end)) {
          hit = &d;
          break;
        }
      if (!hit) {
        i++;
        continue;
      }
      plain_text(s.substr(plain, i - plain), style, spoiler);
      const std::string_view token = s.substr(j, end - j);
      const std::string_view content = s.substr(c0, c1 - c0);
      if (esc || blank(content)) {
        plain_text(token, style, spoiler);  // literal (backslash dropped)
      } else if (hit->style & kCode) {
        push(content, style | kCode, spoiler, {});
      } else if (hit->style & kSpoiler) {
        run(content, style | kSpoiler, next_spoiler_++);
      } else {
        run(content, style | hit->style, spoiler);
      }
      i = plain = end;
    }
    plain_text(s.substr(plain), style, spoiler);
  }

 private:
  // Token `d` at s[j]: content [c0, c1), token end `end`. Content is at least
  // one character, contains no newline, and ends at the first closing delimiter.
  static bool match(std::string_view s, size_t j, const Delim& d, size_t& c0, size_t& c1, size_t& end) {
    if (s.compare(j, d.d.size(), d.d) != 0) return false;
    c0 = j + d.d.size();
    for (size_t k = c0 + 1; k + d.d.size() <= s.size(); k++) {
      if (s[k - 1] == '\n') return false;
      if (s.compare(k, d.d.size(), d.d) != 0) continue;
      // single "_" must be followed by whitespace or the end of the message
      if (d.d == "_" && k + 1 < s.size() && !std::isspace(static_cast<unsigned char>(s[k + 1]))) continue;
      c1 = k;
      end = k + d.d.size();
      return true;
    }
    return false;
  }

  // Plain text: split out links and mentions.
  void plain_text(std::string_view s, uint16_t style, int spoiler) {
    size_t i = 0, start = 0;
    while (i < s.size()) {
      if (s[i] == '@' && i + 25 <= s.size() && is_id(s.substr(i + 1, 24))) {
        push(s.substr(start, i - start), style, spoiler, {});
        push(s.substr(i, 25), style | kMention, spoiler, s.substr(i + 1, 24));
        i = start = i + 25;
        continue;
      }
      if (s[i] == '@' && known_) {  // a custom id: "@" + [A-Za-z0-9_-]{1,64} of someone known
        size_t e = i + 1;
        auto id_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; };
        while (e < s.size() && e - i <= 64 && id_char(s[e])) e++;
        const bool word_start = i == 0 || !id_char(s[i - 1]);
        if (e > i + 1 && word_start && (e == s.size() || !id_char(s[e])) && known_(s.substr(i + 1, e - i - 1))) {
          push(s.substr(start, i - start), style, spoiler, {});
          push(s.substr(i, e - i), style | kMention, spoiler, s.substr(i + 1, e - i - 1));
          i = start = e;
          continue;
        }
      }
      size_t scheme = 0;
      for (std::string_view p : {"https://", "http://", "ftp://"})
        if (s.size() - i > p.size() && std::equal(p.begin(), p.end(), s.begin() + long(i), [](char a, char b) {
              return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            })) {
          scheme = p.size();
          break;
        }
      const bool word_start = i == 0 || !std::isalnum(static_cast<unsigned char>(s[i - 1]));
      if (scheme && word_start && !std::isspace(static_cast<unsigned char>(s[i + scheme]))) {
        size_t e = i + scheme;
        while (e < s.size() && !std::isspace(static_cast<unsigned char>(s[e]))) e++;
        push(s.substr(start, i - start), style, spoiler, {});
        push(s.substr(i, e - i), style | kLink, spoiler, s.substr(i, e - i));
        i = start = e;
        continue;
      }
      i++;
    }
    push(s.substr(start), style, spoiler, {});
  }

  void push(std::string_view t, uint16_t style, int spoiler, std::string_view ref) {
    if (t.empty()) return;
    if (!(style & kSpoiler)) spoiler = -1;
    if (!out_.empty() && out_.back().style == style && out_.back().spoiler == spoiler && ref.empty() &&
        out_.back().ref.empty()) {
      out_.back().text.append(t);
      return;
    }
    out_.push_back({std::string(t), style, spoiler, std::string(ref)});
  }

  std::vector<Span>& out_;
  const KnownId& known_;
  int next_spoiler_ = 0;
};

}  // namespace

bool is_id(std::string_view s) {
  if (s.size() != 24) return false;
  for (char c : s)
    if (!is_hex(c)) return false;
  return true;
}

std::vector<Span> parse(std::string_view text, const KnownId& known_id) {
  std::vector<Span> out;
  Parser(out, known_id).run(text, 0, -1);
  return out;
}

}  // namespace mpp::chatfmt
