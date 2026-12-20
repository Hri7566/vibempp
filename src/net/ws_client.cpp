#include "net/ws_client.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <random>

#include "net/url.h"
#include "net/ws_frame.h"
#include "util/clock.h"

namespace mpp {

namespace {

std::string base64(const unsigned char* d, size_t n) {
  std::string out(4 * ((n + 2) / 3) + 1, '\0');
  int len = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), d, int(n));
  out.resize(size_t(len));
  return out;
}

SSL_CTX* shared_ctx(bool insecure) {
  static SSL_CTX* verify_ctx = [] {
    SSL_CTX* c = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
    SSL_CTX_set_default_verify_paths(c);
    SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return c;
  }();
  static SSL_CTX* insecure_ctx = [] {
    SSL_CTX* c = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return c;
  }();
  return insecure ? insecure_ctx : verify_ctx;
}

// Thin transport over a non-blocking socket, optionally wrapped in TLS.
struct Conn {
  int fd = -1;
  SSL* ssl = nullptr;
  bool want_read_for_write = false;

  ~Conn() {
    if (ssl) {
      SSL_shutdown(ssl);
      SSL_free(ssl);
    }
    if (fd >= 0) ::close(fd);
  }
  // >0 bytes, 0 would block, -1 closed/error
  ssize_t read(void* buf, size_t n) {
    if (ssl) {
      int r = SSL_read(ssl, buf, int(n));
      if (r > 0) return r;
      int e = SSL_get_error(ssl, r);
      if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return 0;
      return -1;
    }
    ssize_t r = ::recv(fd, buf, n, 0);
    if (r > 0) return r;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
  }
  ssize_t write(const void* buf, size_t n) {
    if (ssl) {
      int r = SSL_write(ssl, buf, int(n));
      if (r > 0) return r;
      int e = SSL_get_error(ssl, r);
      if (e == SSL_ERROR_WANT_READ) {
        want_read_for_write = true;
        return 0;
      }
      if (e == SSL_ERROR_WANT_WRITE) return 0;
      return -1;
    }
    ssize_t r = ::send(fd, buf, n, MSG_NOSIGNAL);
    if (r >= 0) return r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    return -1;
  }
};

int remaining_ms(int64_t deadline_us) {
  int64_t r = (deadline_us - Clock::us_steady()) / 1000;
  return r < 0 ? 0 : int(r);
}

bool wait_fd(int fd, short ev, int64_t deadline_us) {
  pollfd p{fd, ev, 0};
  int ms = remaining_ms(deadline_us);
  return ::poll(&p, 1, ms) > 0;
}

}  // namespace

WsClient::WsClient() { wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }

WsClient::~WsClient() {
  stop();
  if (wake_fd_ >= 0) ::close(wake_fd_);
}

void WsClient::wake() {
  uint64_t one = 1;
  [[maybe_unused]] auto r = ::write(wake_fd_, &one, sizeof one);
}

void WsClient::start(Config cfg, Handlers h) {
  stop();
  close_requested_ = false;
  {
    std::lock_guard lk(out_mu_);
    outbox_.clear();
  }
  uint64_t drain;
  [[maybe_unused]] auto r = ::read(wake_fd_, &drain, sizeof drain);
  thread_ = std::thread([this, cfg = std::move(cfg), h = std::move(h)]() mutable { run(std::move(cfg), std::move(h)); });
}

void WsClient::send_text(std::string payload) {
  if (!is_open()) return;
  {
    std::lock_guard lk(out_mu_);
    outbox_.push_back(std::move(payload));
  }
  wake();
}

void WsClient::close(int code) {
  close_code_ = code;
  close_requested_ = true;
  wake();
}

void WsClient::stop() {
  if (thread_.joinable()) {
    close(1000);
    thread_.join();
  }
}

void WsClient::run(Config cfg, Handlers h) {
  int close_code = 1006;
  std::string close_reason;
  auto finish = [&] {
    open_ = false;
    if (h.on_close) h.on_close(close_code, close_reason);
  };

  auto url = parse_url(cfg.url);
  if (!url) {
    close_reason = "invalid url: " + cfg.url;
    return finish();
  }
  const int64_t deadline = Clock::us_steady() + int64_t(cfg.connect_timeout_ms) * 1000;
  Conn c;

  // ---- TCP connect ---------------------------------------------------------
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  if (int gai = ::getaddrinfo(url->host.c_str(), url->port.c_str(), &hints, &res); gai != 0) {
    close_reason = std::string("dns: ") + gai_strerror(gai);
    return finish();
  }
  for (addrinfo* ai = res; ai && c.fd < 0; ai = ai->ai_next) {
    int fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
    if (fd < 0) continue;
    int rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS && wait_fd(fd, POLLOUT, deadline)) {
      int err = 0;
      socklen_t len = sizeof err;
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
      rc = err == 0 ? 0 : -1;
    }
    if (rc == 0) c.fd = fd;
    else ::close(fd);
  }
  ::freeaddrinfo(res);
  if (c.fd < 0) {
    close_reason = "connect failed";
    return finish();
  }
  int one = 1;
  ::setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

  // ---- TLS -----------------------------------------------------------------
  if (url->tls) {
    c.ssl = SSL_new(shared_ctx(cfg.insecure));
    SSL_set_fd(c.ssl, c.fd);
    SSL_set_tlsext_host_name(c.ssl, url->host.c_str());
    if (!cfg.insecure) X509_VERIFY_PARAM_set1_host(SSL_get0_param(c.ssl), url->host.c_str(), 0);
    for (;;) {
      int r = SSL_connect(c.ssl);
      if (r == 1) break;
      int e = SSL_get_error(c.ssl, r);
      short ev = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
      if (!ev || !wait_fd(c.fd, ev, deadline) || close_requested_) {
        char buf[256];
        ERR_error_string_n(ERR_get_error(), buf, sizeof buf);
        long vr = SSL_get_verify_result(c.ssl);
        close_reason = std::string("tls: ") + buf +
                       (vr != X509_V_OK ? std::string(" (") + X509_verify_cert_error_string(vr) + ")" : "");
        return finish();
      }
    }
  }

  // ---- HTTP upgrade --------------------------------------------------------
  unsigned char nonce[16];
  RAND_bytes(nonce, sizeof nonce);
  const std::string key = base64(nonce, sizeof nonce);
  std::string host_hdr = url->host;
  if (host_hdr.find(':') != std::string::npos) host_hdr = "[" + host_hdr + "]";
  if (url->port != (url->tls ? "443" : "80")) host_hdr += ":" + url->port;
  std::string req = "GET " + url->path + " HTTP/1.1\r\nHost: " + host_hdr +
                    "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                    "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: " + cfg.user_agent + "\r\n";
  if (!cfg.origin.empty()) req += "Origin: " + cfg.origin + "\r\n";
  req += "\r\n";
  for (size_t off = 0; off < req.size();) {
    ssize_t w = c.write(req.data() + off, req.size() - off);
    if (w < 0) {
      close_reason = "write failed during handshake";
      return finish();
    }
    if (w == 0 && !wait_fd(c.fd, POLLOUT | POLLIN, deadline)) {
      close_reason = "handshake timeout";
      return finish();
    }
    off += size_t(w);
  }
  std::string resp;
  size_t hdr_end = std::string::npos;
  char rbuf[16384];
  while (hdr_end == std::string::npos) {
    ssize_t r = c.read(rbuf, sizeof rbuf);
    if (r < 0) {
      close_reason = "connection closed during handshake";
      return finish();
    }
    if (r == 0) {
      if (!wait_fd(c.fd, POLLIN, deadline) || close_requested_) {
        close_reason = "handshake timeout";
        return finish();
      }
      continue;
    }
    resp.append(rbuf, size_t(r));
    hdr_end = resp.find("\r\n\r\n");
    if (resp.size() > 65536) {
      close_reason = "handshake response too large";
      return finish();
    }
  }
  {
    std::string status = resp.substr(0, resp.find("\r\n"));
    if (status.find(" 101") == std::string::npos) {
      close_reason = "handshake rejected: " + status;
      return finish();
    }
    // Validate Sec-WebSocket-Accept
    static const char* kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string acc_src = key + kGuid;
    unsigned char sha[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(acc_src.data()), acc_src.size(), sha);
    const std::string expect = base64(sha, sizeof sha);
    std::string lower = resp.substr(0, hdr_end);
    for (auto& ch : lower) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    size_t p = lower.find("sec-websocket-accept:");
    if (p == std::string::npos) {
      close_reason = "missing Sec-WebSocket-Accept";
      return finish();
    }
    p += 21;
    while (p < resp.size() && resp[p] == ' ') p++;
    if (resp.compare(p, expect.size(), expect) != 0) {
      close_reason = "bad Sec-WebSocket-Accept";
      return finish();
    }
  }

  // ---- open ----------------------------------------------------------------
  open_ = true;
  if (h.on_open) h.on_open();

  ws::Decoder dec;
  std::mt19937 rng(std::random_device{}());
  std::string wbuf;  // encoded, not yet written
  size_t woff = 0;
  std::vector<std::string> batch;
  bool sent_close = false;
  int64_t close_deadline = 0;
  bool done = false;

  auto queue_frame = [&](uint8_t op, std::string_view pl) {
    ws::encode_frame(wbuf, op, pl, true, rng());
    stats_.frames_out.fetch_add(1, std::memory_order_relaxed);
  };

  auto sink = [&](const ws::Decoder::Message& m) {
    stats_.frames_in.fetch_add(1, std::memory_order_relaxed);
    switch (m.opcode) {
      case ws::kText:
        if (h.on_text) h.on_text(m.payload);
        break;
      case ws::kBinary:
        if (h.on_binary) h.on_binary(m.payload);
        break;
      case ws::kPing:
        queue_frame(ws::kPong, m.payload);
        break;
      case ws::kClose: {
        if (m.payload.size() >= 2) {
          close_code = (uint8_t(m.payload[0]) << 8) | uint8_t(m.payload[1]);
          close_reason.assign(m.payload.substr(2));
        } else {
          close_code = 1005;
        }
        if (!sent_close) {
          std::string pl{char(close_code >> 8), char(close_code & 0xFF)};
          queue_frame(ws::kClose, pl);
          sent_close = true;
        }
        done = true;
        break;
      }
      default:
        break;
    }
  };

  // bytes that arrived together with the HTTP response
  if (resp.size() > hdr_end + 4) {
    const auto* extra = reinterpret_cast<const uint8_t*>(resp.data() + hdr_end + 4);
    size_t n = resp.size() - hdr_end - 4;
    stats_.bytes_in.fetch_add(n, std::memory_order_relaxed);
    if (!dec.feed(extra, n, sink)) {
      close_reason = dec.error();
      return finish();
    }
  }

  while (!done) {
    if (close_requested_ && !sent_close) {
      int code = close_code_.load();
      std::string pl{char(code >> 8), char(code & 0xFF)};
      queue_frame(ws::kClose, pl);
      sent_close = true;
      close_code = code;
      close_reason = "client closed";
      close_deadline = Clock::us_steady() + 1'000'000;
    }
    {
      std::lock_guard lk(out_mu_);
      batch.swap(outbox_);
    }
    if (!sent_close)
      for (auto& s : batch) queue_frame(ws::kText, s);
    batch.clear();

    // flush as much as the socket takes
    c.want_read_for_write = false;
    while (woff < wbuf.size()) {
      ssize_t w = c.write(wbuf.data() + woff, wbuf.size() - woff);
      if (w < 0) {
        close_reason = "write error";
        return finish();
      }
      if (w == 0) break;
      woff += size_t(w);
      stats_.bytes_out.fetch_add(size_t(w), std::memory_order_relaxed);
    }
    if (woff == wbuf.size()) {
      wbuf.clear();
      woff = 0;
    }
    if (sent_close && wbuf.empty() && close_deadline && Clock::us_steady() > close_deadline) break;

    // read everything available
    for (;;) {
      ssize_t r = c.read(rbuf, sizeof rbuf);
      if (r < 0) {
        if (!sent_close) close_reason = close_reason.empty() ? "connection lost" : close_reason;
        done = true;
        break;
      }
      if (r == 0) break;
      stats_.bytes_in.fetch_add(size_t(r), std::memory_order_relaxed);
      if (!dec.feed(reinterpret_cast<uint8_t*>(rbuf), size_t(r), sink)) {
        close_code = 1002;
        close_reason = dec.error();
        done = true;
        break;
      }
      if (done) break;
    }
    if (done) {
      // best-effort flush of a close echo
      if (!wbuf.empty()) c.write(wbuf.data() + woff, wbuf.size() - woff);
      break;
    }

    pollfd pf[2];
    pf[0] = {c.fd, short(POLLIN | (wbuf.empty() ? 0 : POLLOUT)), 0};
    pf[1] = {wake_fd_, POLLIN, 0};
    int timeout = close_deadline ? 50 : 1000;
    ::poll(pf, 2, timeout);
    if (pf[1].revents & POLLIN) {
      uint64_t v;
      [[maybe_unused]] auto rr = ::read(wake_fd_, &v, sizeof v);
    }
    if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL) && !(pf[0].revents & POLLIN)) {
      close_reason = "socket hangup";
      break;
    }
  }
  return finish();
}

}  // namespace mpp
