#pragma once
// Tiny persistent key=value store at $XDG_CONFIG_HOME/vibempp/config
#include <map>
#include <string>

namespace mpp {

class Config {
 public:
  void load();
  void save() const;
  std::string get(const std::string& k, const std::string& def = {}) const;
  float get_float(const std::string& k, float def) const;
  void set(const std::string& k, const std::string& v) { kv_[k] = v; }
  std::string path() const;

 private:
  std::map<std::string, std::string> kv_;
};

}  // namespace mpp
