// Drawings from the "Multiplayer Piano Optimizations [Drawing]" userscript
// (zackiboiz, MIT): shapes sent to everyone in the room as
//   {"m":"custom","data":{"drawboard":"<base64 payload>"},"target":{"mode":"subscribed"}}
// The payload: <uleb128 count> <op>* <uleb128 delayMs>*, little-endian. Ops:
//   0 clear the sender's shapes          1 clear shapes by uuid
//   2 line                                3 start a chain (style + point)
//   4 continue the chain (points + uuids) 5 filled triangle
//   6/7 stroked/filled ellipse            8 text
//   9/10 stroked/filled polygon
// Coordinates are 0..0xFFFF across the window. Shapes live lifeMs, then fade
// out over fadeMs. This file is the wire format and the shape list; drawing
// and input live in the app.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mpp::drawboard {

struct Style {
  uint8_t r = 0, g = 0, b = 0;
  float alpha = 1;     // the "transparency" byte / 255
  uint32_t width = 3;  // line width, px
  uint32_t life_ms = 5000, fade_ms = 3000;
};

enum class Kind : uint8_t { Line, Triangle, Ellipse, Text, Polygon };

struct Shape {
  Kind kind = Kind::Line;
  bool fill = false;  // ellipse / polygon
  Style style;
  std::vector<float> pts;  // 0..1: line x1 y1 x2 y2; triangle 3 points; ellipse cx cy rx ry; text x y; polygon points
  // text
  std::string text;
  uint32_t font_size = 12;
  float rotation = 0;   // turns (0..1)
  uint8_t options = 0;  // align (2 bits), bold, italic, underline, line-through, font (2 bits)
  uint32_t uuid = 0;
  std::string owner;  // sender id as the server gave it
  bool bot = false;
  double t0 = 0;  // when it appeared (local ms)
  // 1 while alive, then down to 0 over the fade; < 0 once gone
  float alpha_at(double now) const;
};

// One decoded op, with when to apply it (ms after receipt, cumulative).
struct Op {
  int type = -1;
  double delay = 0;
  Shape shape;                  // 2, 5..10 (and 3's style and start point)
  std::vector<uint32_t> uuids;  // 1
  struct Point {
    uint16_t x, y;
    uint32_t uuid;
  };
  std::vector<Point> chain;  // 4
  uint16_t x = 0, y = 0;     // 3
};

// Decodes a payload (raw bytes). False if it is malformed; ops decoded before
// an unknown op are kept, like the script.
bool decode(std::string_view bytes, std::vector<Op>& out);
std::string base64_decode(std::string_view s);  // accepts url-safe and missing padding
std::string base64_encode(std::string_view bytes);

// Builds a payload from ops with their timestamps (consecutive 1s and 4s merge, like the script).
class Encoder {
 public:
  void clear_user(double t);
  void clear_shapes(const std::vector<uint32_t>& uuids, double t);
  void line(const Style& s, float x1, float y1, float x2, float y2, uint32_t uuid, double t);
  void start_chain(const Style& s, float x, float y, double t);
  void continue_chain(float x, float y, uint32_t uuid, double t);
  bool empty() const { return ops_.empty(); }
  std::string take();  // the payload (raw bytes); empties the encoder

 private:
  struct Pending {
    int type;
    std::string bytes;            // the op, or for 1/4 everything after the count
    std::vector<uint32_t> uuids;  // 1
    std::vector<Op::Point> pts;   // 4
    double t;
  };
  std::vector<Pending> ops_;
};

// The shapes on screen.
class Board {
 public:
  // Applies an op from `owner` (bot: their tag) at `now`.
  void apply(const Op& op, const std::string& owner, bool bot, double now);
  void add(Shape s) { shapes_.push_back(std::move(s)); }
  // Removes shapes within `radius` of (x, y) (all 0..1, like the script) and
  // returns their uuids. Text needs its size on screen: text_hit decides those
  // (none given: text isn't erased).
  std::vector<uint32_t> erase(float x, float y, float radius,
                              const std::function<bool(const Shape&, float x, float y, float r)>& text_hit = {});
  void clear_owner(const std::string& owner);
  void prune(double now);  // drops faded-out shapes
  void clear() {
    shapes_.clear();
    chains_.clear();
  }
  const std::vector<Shape>& shapes() const { return shapes_; }

 private:
  std::vector<Shape> shapes_;
  struct Chain {
    Style style;
    uint16_t x, y;
  };
  std::unordered_map<std::string, Chain> chains_;
};

uint32_t new_uuid();

}  // namespace mpp::drawboard
