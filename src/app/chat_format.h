#pragma once
// MPP.net chat formatting (mirrors the site's chat.ts/util.ts):
//   ||spoiler||  `code` ``code`` ```code```  ***bold italic***  **bold**  *italic*
//   ___italic underline___  __underline__  _italic_  ~~strike~~
// Earlier alternatives win at the same position, content is non-empty and on
// one line, formatting nests (code does not), and a leading backslash prints a
// token literally. Plain text also gets links (http/https/ftp://...) and
// mentions ("@" + 24 hex id). No SDL dependency, so it is unit-tested.
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mpp::chatfmt {

enum Style : uint16_t {
  kBold = 1,
  kItalic = 2,
  kUnderline = 4,
  kStrike = 8,
  kCode = 16,
  kSpoiler = 32,
  kLink = 64,
  kMention = 128,
};

struct Span {
  std::string text;
  uint16_t style = 0;
  int spoiler = -1;  // which spoiler of the message (0, 1, ...) if kSpoiler
  std::string ref;   // kLink: url; kMention: the user id
};

// known_id (optional): also treat "@word" as a mention when it says yes. Some
// accounts have custom ids instead of 24 hex digits (e.g. "@hri7566"); the
// caller knows who is in the room.
using KnownId = std::function<bool(std::string_view)>;
std::vector<Span> parse(std::string_view text, const KnownId& known_id = {});

// True if `s` is exactly 24 lowercase hex digits (an MPP id).
bool is_id(std::string_view s);

}  // namespace mpp::chatfmt
