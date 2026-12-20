#include "net/url.h"

namespace mpp {

std::optional<Url> parse_url(std::string_view s) {
  Url u;
  auto take = [&](std::string_view pfx) {
    if (s.substr(0, pfx.size()) == pfx) {
      s.remove_prefix(pfx.size());
      return true;
    }
    return false;
  };
  if (take("wss://") || take("https://")) u.tls = true;
  else if (take("ws://") || take("http://")) u.tls = false;
  else return std::nullopt;

  size_t slash = s.find('/');
  std::string_view auth = s.substr(0, slash);
  if (slash != std::string_view::npos) u.path = std::string(s.substr(slash));
  if (auth.empty()) return std::nullopt;
  if (auth.front() == '[') {  // IPv6 literal
    size_t close = auth.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    u.host = std::string(auth.substr(1, close - 1));
    auth.remove_prefix(close + 1);
    if (!auth.empty()) {
      if (auth.front() != ':') return std::nullopt;
      u.port = std::string(auth.substr(1));
    }
  } else {
    size_t colon = auth.rfind(':');
    u.host = std::string(auth.substr(0, colon));
    if (colon != std::string_view::npos) u.port = std::string(auth.substr(colon + 1));
  }
  if (u.host.empty()) return std::nullopt;
  if (u.port.empty()) u.port = u.tls ? "443" : "80";
  for (char c : u.port)
    if (c < '0' || c > '9') return std::nullopt;
  return u;
}

}  // namespace mpp
