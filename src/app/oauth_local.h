#pragma once
// Receives an OAuth redirect on http://127.0.0.1:<port>/?callback=discord&code=...
// so a desktop app can finish a browser login (the site's own redirect page
// would use the code itself). One request at a time; a background thread
// accepts and answers with a short "you can close this tab" page.

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

class OAuthLocal {
 public:
  ~OAuthLocal() { stop(); }
  // Listens on 127.0.0.1:port. False (with error()) if the port is taken.
  bool start(int port);
  void stop();
  bool running() const { return fd_.load() >= 0; }
  // The code once the browser came back (consumed by the call), or nothing.
  std::optional<std::string> take_code();
  // Set when the redirect carried an error (e.g. the user pressed Cancel).
  std::optional<std::string> take_error();
  const std::string& error() const { return start_error_; }

  // The redirect URI to register with Discord and send in the authorize URL.
  static std::string redirect_uri(int port);
  static std::string origin(int port);  // what the backend derives the redirect URI from
  static std::string url_encode(const std::string& s);

 private:
  void run();
  std::atomic<int> fd_{-1};
  std::thread th_;
  std::mutex mu_;
  std::optional<std::string> code_, err_;
  std::string start_error_;
};
