#pragma once
// Minimal, dependency-light WebSocket client (ws:// and wss:// via OpenSSL).
// Runs its own I/O thread; callbacks fire on that thread. In the browser build
// (ws_client_web.cpp) it wraps the page's WebSocket and callbacks fire on the
// main thread.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mpp {

class WsClient {
 public:
  struct Config {
    std::string url;
    std::string origin;  // empty = no Origin header
    std::string user_agent = "vibempp/0.1 (C++ MPP client)";
    int connect_timeout_ms = 10000;
    bool insecure = false;  // skip TLS certificate verification
  };
  struct Handlers {
    std::function<void()> on_open;
    std::function<void(std::string_view)> on_text;
    std::function<void(std::string_view)> on_binary;
    // Called exactly once per start(), after which the thread exits.
    std::function<void(int code, const std::string& reason)> on_close;
  };
  struct Stats {
    std::atomic<uint64_t> bytes_in{0}, bytes_out{0}, frames_in{0}, frames_out{0};
  };

  WsClient();
  ~WsClient();
  WsClient(const WsClient&) = delete;
  WsClient& operator=(const WsClient&) = delete;

  void start(Config cfg, Handlers h);  // stops any previous connection first
  void send_text(std::string payload);  // thread-safe; dropped unless open
  void close(int code = 1000);          // thread-safe, asynchronous
  void stop();                          // close + join
  bool is_open() const { return open_.load(std::memory_order_acquire); }
  const Stats& stats() const { return stats_; }

 private:
  void run(Config cfg, Handlers h);
  void wake();

  std::thread thread_;
  std::atomic<bool> open_{false};
  std::atomic<bool> close_requested_{false};
  std::atomic<int> close_code_{1000};
  int wake_fd_ = -1;  // eventfd
#ifdef __EMSCRIPTEN__
  // the browser's WebSocket (ws_client_web.cpp): events arrive on the main thread
  struct Web;
  Web* web_ = nullptr;
  friend struct Web;
#endif
  std::mutex out_mu_;
  std::vector<std::string> outbox_;
  Stats stats_;
};

}  // namespace mpp
