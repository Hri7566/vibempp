// WsClient for the browser build: the page's own WebSocket via Emscripten.
// The browser does TLS and sets the Origin header (the page's origin) and the
// User-Agent itself, so those config fields are ignored here.
#include <emscripten/websocket.h>

#include "net/ws_client.h"

namespace mpp {

struct WsClient::Web {
  WsClient* owner = nullptr;
  Handlers h;
  EMSCRIPTEN_WEBSOCKET_T sock = 0;
  bool closed = false;  // on_close already called

  void finish(int code, const std::string& reason) {
    if (closed) return;
    closed = true;
    owner->open_.store(false, std::memory_order_release);
    if (h.on_close) h.on_close(code, reason);
  }

  static bool on_open(int, const EmscriptenWebSocketOpenEvent*, void* ud) {
    auto* w = static_cast<Web*>(ud);
    w->owner->open_.store(true, std::memory_order_release);
    if (w->h.on_open) w->h.on_open();
    return true;
  }
  static bool on_message(int, const EmscriptenWebSocketMessageEvent* e, void* ud) {
    auto* w = static_cast<Web*>(ud);
    w->owner->stats_.frames_in++;
    w->owner->stats_.bytes_in += e->numBytes;
    if (e->isText) {
      // numBytes counts the terminating NUL Emscripten appends to text
      const size_t n = e->numBytes ? e->numBytes - 1 : 0;
      if (w->h.on_text) w->h.on_text(std::string_view(reinterpret_cast<const char*>(e->data), n));
    } else if (w->h.on_binary) {
      w->h.on_binary(std::string_view(reinterpret_cast<const char*>(e->data), e->numBytes));
    }
    return true;
  }
  static bool on_error(int, const EmscriptenWebSocketErrorEvent*, void*) {
    return true;  // a close event always follows
  }
  static bool on_close(int, const EmscriptenWebSocketCloseEvent* e, void* ud) {
    auto* w = static_cast<Web*>(ud);
    w->finish(e->code ? int(e->code) : 1006, e->reason);
    return true;
  }
};

WsClient::WsClient() = default;
WsClient::~WsClient() { stop(); }

void WsClient::start(Config cfg, Handlers h) {
  stop();
  close_requested_ = false;
  web_ = new Web{this, std::move(h)};
  EmscriptenWebSocketCreateAttributes attr;
  emscripten_websocket_init_create_attributes(&attr);
  attr.url = cfg.url.c_str();
  attr.protocols = nullptr;
  attr.createOnMainThread = true;
  const EMSCRIPTEN_WEBSOCKET_T s = emscripten_websocket_new(&attr);
  if (s <= 0) {
    web_->finish(1006, "could not create a WebSocket for " + cfg.url);
    return;
  }
  web_->sock = s;
  emscripten_websocket_set_onopen_callback(s, web_, &Web::on_open);
  emscripten_websocket_set_onmessage_callback(s, web_, &Web::on_message);
  emscripten_websocket_set_onerror_callback(s, web_, &Web::on_error);
  emscripten_websocket_set_onclose_callback(s, web_, &Web::on_close);
}

void WsClient::send_text(std::string payload) {
  if (!web_ || !web_->sock || !is_open()) return;
  stats_.frames_out++;
  stats_.bytes_out += payload.size();
  emscripten_websocket_send_utf8_text(web_->sock, payload.c_str());
}

void WsClient::close(int code) {
  if (!web_ || !web_->sock) return;
  close_requested_ = true;
  emscripten_websocket_close(web_->sock, uint16_t(code), "");
}

void WsClient::stop() {
  if (!web_) return;
  Web* w = web_;
  web_ = nullptr;
  if (w->sock) {
    emscripten_websocket_close(w->sock, 1000, "");
    emscripten_websocket_delete(w->sock);  // also drops its callbacks
  }
  w->finish(1000, "");  // exactly one on_close per start(), as natively
  delete w;
  open_.store(false, std::memory_order_release);
}

void WsClient::run(Config, Handlers) {}
void WsClient::wake() { (void)wake_fd_; }  // natively an eventfd; unused here

}  // namespace mpp
