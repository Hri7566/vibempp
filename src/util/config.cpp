#include "util/config.h"

#include <sys/stat.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace mpp {

std::string Config::path() const {
  if (const char* x = std::getenv("VIBEMPP_CONFIG")) return x;
  std::string base;
  if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x) base = x;
  else if (const char* h = std::getenv("HOME")) base = std::string(h) + "/.config";
  else base = ".";
  return base + "/vibempp/config";
}

#ifdef __EMSCRIPTEN__
// The browser build keeps the same "key=value" text in localStorage.
EM_JS(char*, vibempp_config_read, (), {
  let s = null;
  try { s = localStorage.getItem("vibempp_config"); } catch (e) {}
  return s === null ? 0 : stringToNewUTF8(s);
});
EM_JS(void, vibempp_config_write, (const char* s), {
  try { localStorage.setItem("vibempp_config", UTF8ToString(s)); } catch (e) {}
});
// The token lives where the site keeps it, localStorage.token, so a page on the
// site's origin shares the login with it.
EM_JS(char*, vibempp_token_read, (), {
  let t = null;
  try { t = localStorage.getItem("token"); } catch (e) {}
  return t ? stringToNewUTF8(t) : 0;
});
EM_JS(void, vibempp_token_write, (const char* t), {
  try {
    const s = UTF8ToString(t);
    if (s) localStorage.setItem("token", s); else localStorage.removeItem("token");
  } catch (e) {}
});

void Config::load() {
  char* raw = vibempp_config_read();  // null on a first visit: the token may still be there
  std::istringstream f(raw ? raw : "");
  free(raw);
  std::string line;
  while (std::getline(f, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos || line.empty() || line[0] == '#') continue;
    kv_[line.substr(0, eq)] = line.substr(eq + 1);
  }
  kv_.erase("token");  // older builds kept it here
  if (char* t = vibempp_token_read()) {
    kv_["token"] = t;
    free(t);
  }
}

void Config::save() const {
  std::string out;
  for (auto& [k, v] : kv_)
    if (k != "token") out += k + '=' + v + '\n';
  vibempp_config_write(out.c_str());
  auto it = kv_.find("token");
  vibempp_token_write(it == kv_.end() ? "" : it->second.c_str());
}
#else
void Config::load() {
  std::ifstream f(path());
  std::string line;
  while (std::getline(f, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos || line.empty() || line[0] == '#') continue;
    kv_[line.substr(0, eq)] = line.substr(eq + 1);
  }
}

void Config::save() const {
  std::filesystem::path p = path();
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  const std::string tmp = p.string() + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    for (auto& [k, v] : kv_) f << k << '=' << v << '\n';
  }
  ::chmod(tmp.c_str(), 0600);  // holds the auth token
  std::filesystem::rename(tmp, p, ec);
}
#endif

std::string Config::get(const std::string& k, const std::string& def) const {
  auto it = kv_.find(k);
  return it == kv_.end() ? def : it->second;
}

float Config::get_float(const std::string& k, float def) const {
  auto it = kv_.find(k);
  if (it == kv_.end()) return def;
  char* end;
  float v = std::strtof(it->second.c_str(), &end);
  return end == it->second.c_str() ? def : v;
}

}  // namespace mpp
