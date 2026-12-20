#include "app/oauth_local.h"

#ifndef __EMSCRIPTEN__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cctype>
#include <cerrno>
#include <cstring>

namespace {

#ifndef __EMSCRIPTEN__  // the local listener's helpers
std::string url_decode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+') out += ' ';
    else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
             std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      out += char(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

// value of `key` in the query of a request target like "/?a=1&b=2"
std::optional<std::string> query_param(std::string_view target, std::string_view key) {
  const auto q = target.find('?');
  if (q == std::string_view::npos) return std::nullopt;
  std::string_view rest = target.substr(q + 1);
  while (!rest.empty()) {
    const auto amp = rest.find('&');
    std::string_view kv = rest.substr(0, amp);
    const auto eq = kv.find('=');
    if (kv.substr(0, eq) == key) return url_decode(eq == std::string_view::npos ? "" : kv.substr(eq + 1));
    if (amp == std::string_view::npos) break;
    rest = rest.substr(amp + 1);
  }
  return std::nullopt;
}
#endif

#ifndef __EMSCRIPTEN__
void reply(int c, const char* status, const char* body) {
  std::string r = std::string("HTTP/1.1 ") + status +
                  "\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nCache-Control: no-store\r\n"
                  "Content-Length: " + std::to_string(std::strlen(body)) + "\r\n\r\n" + body;
  (void)!::send(c, r.data(), r.size(), MSG_NOSIGNAL);
}
#endif

}  // namespace

std::string OAuthLocal::url_encode(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
    else {
      char b[4];
      std::snprintf(b, sizeof b, "%%%02X", c);
      out += b;
    }
  }
  return out;
}

std::string OAuthLocal::origin(int port) { return "http://127.0.0.1:" + std::to_string(port); }
std::string OAuthLocal::redirect_uri(int port) { return origin(port) + "/?callback=discord"; }

#ifdef __EMSCRIPTEN__
// A web page can't listen on a port; the browser build has no Discord login.
bool OAuthLocal::start(int) {
  start_error_ = "not available in the browser version";
  return false;
}
void OAuthLocal::stop() {}
void OAuthLocal::run() {}
#else
bool OAuthLocal::start(int port) {
  stop();
  start_error_.clear();
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    start_error_ = std::strerror(errno);
    return false;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // never reachable from other machines
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || ::listen(fd, 4) < 0) {
    start_error_ = "port " + std::to_string(port) + ": " + std::strerror(errno);
    ::close(fd);
    return false;
  }
  fd_ = fd;
  th_ = std::thread([this] { run(); });
  return true;
}

void OAuthLocal::stop() {
  const int fd = fd_.exchange(-1);
  if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
  if (th_.joinable()) th_.join();
  if (fd >= 0) ::close(fd);
}

void OAuthLocal::run() {
  for (;;) {
    const int lfd = fd_.load();
    if (lfd < 0) return;
    pollfd p{lfd, POLLIN, 0};
    if (::poll(&p, 1, 200) <= 0) continue;
    if (fd_.load() < 0) return;
    const int c = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) continue;
    timeval tv{2, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string req;
    char buf[2048];
    while (req.find("\r\n") == std::string::npos && req.size() < 8192) {
      const ssize_t n = ::recv(c, buf, sizeof buf, 0);
      if (n <= 0) break;
      req.append(buf, size_t(n));
    }
    // "GET /?callback=discord&code=... HTTP/1.1"
    std::string_view line(req);
    line = line.substr(0, line.find("\r\n"));
    const auto sp1 = line.find(' '), sp2 = line.rfind(' ');
    std::string_view target = sp1 != std::string_view::npos && sp2 > sp1 ? line.substr(sp1 + 1, sp2 - sp1 - 1) : "";
    const auto code = query_param(target, "code");
    const auto err = query_param(target, "error");
    if (code && !code->empty()) {
      reply(c, "200 OK",
            "<!DOCTYPE html><meta charset=utf-8><title>vibempp</title>"
            "<body style='font:16px sans-serif;background:#1c1c1e;color:#eee;padding:40px'>"
            "<h2>Logged in with Discord</h2><p>You can close this tab and go back to vibempp.</p>");
      std::lock_guard lk(mu_);
      code_ = *code;
    } else if (err) {
      reply(c, "200 OK",
            "<!DOCTYPE html><meta charset=utf-8><title>vibempp</title>"
            "<body style='font:16px sans-serif;background:#1c1c1e;color:#eee;padding:40px'>"
            "<h2>Discord login cancelled</h2><p>You can close this tab.</p>");
      std::lock_guard lk(mu_);
      err_ = *err;
    } else {
      reply(c, "404 Not Found", "not found");  // favicon etc.
    }
    ::close(c);
  }
}

#endif

std::optional<std::string> OAuthLocal::take_code() {
  std::lock_guard lk(mu_);
  auto v = std::move(code_);
  code_.reset();
  return v;
}

std::optional<std::string> OAuthLocal::take_error() {
  std::lock_guard lk(mu_);
  auto v = std::move(err_);
  err_.reset();
  return v;
}
