#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace mpp {

struct Url {
  bool tls = false;
  std::string host;
  std::string port;
  std::string path = "/";
};

// Parses ws:// and wss:// URLs (also accepts http/https as aliases).
std::optional<Url> parse_url(std::string_view s);

}  // namespace mpp
