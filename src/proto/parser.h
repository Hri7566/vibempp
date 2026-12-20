#pragma once
#include <memory>
#include <string_view>
#include <vector>

#include "proto/messages.h"

namespace mpp {

// Parses one websocket text payload (a JSON array of message objects).
// Not thread-safe; keep one Parser per thread (it reuses simdjson buffers).
class Parser {
 public:
  Parser();
  ~Parser();
  // Appends decoded messages to `out`. Returns false if the payload is not a
  // JSON array; individual malformed messages are skipped, not fatal.
  bool parse(std::string_view json, std::vector<ServerMsg>& out);

  // Strips HTML tags and decodes the handful of entities MPP uses.
  static std::string strip_html(std::string_view html);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mpp
