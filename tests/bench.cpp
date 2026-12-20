// mpp_bench: micro/meso benchmarks for the client core + a headless network
// load client.
//
//   mpp_bench                 run all micro benchmarks
//   mpp_bench micro [filter]  only benchmarks whose name contains filter
//   mpp_bench net URL SECS [UPDATE_HZ]
//                             connect a headless MppClient, process for SECS
//                             seconds calling update() UPDATE_HZ times/s
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/synth.h"
#include "core/client.h"
#include "net/ws_client.h"
#include "net/ws_frame.h"
#include "proto/notes.h"
#include "proto/parser.h"
#include "proto/writer.h"
#include "util/clock.h"

using namespace mpp;
using clk = std::chrono::steady_clock;

namespace {

template <class T>
inline void keep(T&& v) {
  asm volatile("" : : "g"(&v) : "memory");
}

struct Result {
  double ns_per_op;
  double ops_per_s;
};

// Runs fn(iterations) in growing batches until >=0.25 s, 5 trials, reports the
// median trial. fn must perform `iters` operations.
Result measure(const std::function<void(size_t)>& fn) {
  size_t iters = 1;
  for (;;) {
    auto t0 = clk::now();
    fn(iters);
    double s = std::chrono::duration<double>(clk::now() - t0).count();
    if (s > 0.05) {
      iters = size_t(double(iters) * 0.25 / s) + 1;
      break;
    }
    iters *= 4;
  }
  std::vector<double> trials;
  for (int t = 0; t < 5; t++) {
    auto t0 = clk::now();
    fn(iters);
    trials.push_back(std::chrono::duration<double, std::nano>(clk::now() - t0).count() / double(iters));
  }
  std::sort(trials.begin(), trials.end());
  return {trials[2], 1e9 / trials[2]};
}

const char* g_filter = nullptr;
bool want(const char* name) { return !g_filter || std::strstr(name, g_filter); }

void row(const char* name, Result r, double bytes_per_op = 0, const char* unit = "op") {
  if (bytes_per_op > 0)
    std::printf("%-44s %10.1f ns/%s %12.0f %s/s %9.1f MiB/s\n", name, r.ns_per_op, unit, r.ops_per_s, unit,
                bytes_per_op * r.ops_per_s / 1048576.0);
  else
    std::printf("%-44s %10.1f ns/%s %12.0f %s/s\n", name, r.ns_per_op, unit, r.ops_per_s, unit);
}

std::mt19937 rng(7);
std::string hexid() {
  char b[25];
  std::snprintf(b, sizeof b, "%08x%08x%08x", unsigned(rng()), unsigned(rng()), unsigned(rng()));
  return b;
}

std::string participant(const std::string& id) {
  return "{\"_id\":\"" + id + "\",\"id\":\"" + id + "\",\"name\":\"Player ♪ " + id.substr(0, 4) +
         "\",\"color\":\"#ff8ff9\",\"x\":\"" + std::to_string(rng() % 100) + ".25\",\"y\":\"" + std::to_string(rng() % 100) +
         ".5\"}";
}

std::string note_msg(int notes) {
  std::string s = "[{\"m\":\"n\",\"t\":1700000000123,\"p\":\"" + hexid() + "\",\"n\":[";
  for (int i = 0; i < notes; i++) {
    if (i) s += ',';
    s += "{\"n\":\"" + std::string(kKeyNames[rng() % 88]) + "\",\"v\":0." + std::to_string(rng() % 999) +
         (i ? ",\"d\":" + std::to_string(rng() % 200) : "") + "}";
  }
  return s + "]}]";
}
std::string mouse_msg() {
  return "[{\"m\":\"m\",\"id\":\"" + hexid() + "\",\"x\":\"" + std::to_string(rng() % 100) + ".12\",\"y\":\"" +
         std::to_string(rng() % 100) + ".98\"}]";
}
std::string chat_msg() {
  return "[{\"m\":\"a\",\"id\":\"9ad74fe6\",\"t\":1700000000000,\"a\":\"hello there, this is a typical chat line 🎹\",\"p\":" +
         participant(hexid()) + "}]";
}
std::string ch_msg(int ppl) {
  std::string s = "[{\"m\":\"ch\",\"p\":\"me\",\"ch\":{\"_id\":\"lobby\",\"count\":" + std::to_string(ppl) +
                  ",\"settings\":{\"lobby\":true,\"color\":\"#73b3cc\",\"color2\":\"#273546\",\"limit\":20}},\"ppl\":[";
  for (int i = 0; i < ppl; i++) s += (i ? "," : "") + participant(hexid());
  return s + "]}]";
}
std::string ls_msg(int rooms) {
  std::string s = "[{\"m\":\"ls\",\"c\":true,\"u\":[";
  for (int i = 0; i < rooms; i++)
    s += std::string(i ? "," : "") + "{\"_id\":\"Room " + std::to_string(i) + "\",\"id\":\"Room " + std::to_string(i) +
         "\",\"count\":" + std::to_string(rng() % 30) +
         ",\"settings\":{\"visible\":true,\"chat\":true,\"limit\":50,\"color\":\"#3b5054\"},\"crown\":{\"userId\":\"" +
         hexid() + "\",\"time\":1,\"startPos\":{\"x\":1,\"y\":2},\"endPos\":{\"x\":3,\"y\":4}}}";
  return s + "]}]";
}

struct NullListener : MppClient::Listener {
  uint64_t notes = 0;
  void on_note(const Participant*, int, float, bool, double, bool) override { notes++; }
};

// ------------------------------------------------------------------ micro
void bench_parse() {
  Parser p;
  std::vector<ServerMsg> out;
  struct Case {
    const char* name;
    std::string json;
  } cases[] = {
      {"parse n (1 note)", note_msg(1)},     {"parse n (20 notes)", note_msg(20)},
      {"parse n (200 notes, black MIDI)", note_msg(200)},
      {"parse m (cursor)", mouse_msg()},     {"parse a (chat)", chat_msg()},
      {"parse ch (100 participants)", ch_msg(100)}, {"parse ls (300 rooms)", ls_msg(300)},
  };
  for (auto& c : cases) {
    if (!want(c.name)) continue;
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) {
        out.clear();
        p.parse(c.json, out);
        keep(out);
      }
    });
    row(c.name, r, double(c.json.size()), "msg");
  }
}

void bench_write() {
  out::OutNote notes[20];
  for (int i = 0; i < 20; i++) notes[i] = {uint8_t(rng() % 88), i % 2 == 1, 0.5f, i * 10};
  if (want("write n (20 notes)")) {
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) keep(out::notes(1700000000123.0, notes, 20));
    });
    row("write n (20 notes)", r, double(out::notes(1700000000123.0, notes, 20).size()), "msg");
  }
  if (want("write m")) {
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) keep(out::mouse(float(i % 100), 42.5f));
    });
    row("write m", r, 0, "msg");
  }
  const std::string text(400, 'x');
  if (want("write a (400 chars, escaping scan)")) {
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) keep(out::chat(text));
    });
    row("write a (400 chars, escaping scan)", r, double(text.size()), "msg");
  }
}

void bench_ws() {
  // decode a stream of many small server frames (typical MPP traffic)
  std::string stream;
  const std::string m = mouse_msg();
  for (int i = 0; i < 20000; i++) ws::encode_frame(stream, ws::kText, m, false, 0);
  if (want("ws decode small frames (16 KiB reads)")) {
    uint64_t got = 0;
    auto r = measure([&](size_t n) {
      for (size_t it = 0; it < n; it++) {
        ws::Decoder d;
        for (size_t off = 0; off < stream.size(); off += 16384) {
          size_t len = std::min<size_t>(16384, stream.size() - off);
          d.feed(reinterpret_cast<const uint8_t*>(stream.data() + off), len, [&](auto&) { got++; });
        }
      }
    });
    row("ws decode small frames (16 KiB reads)", {r.ns_per_op / 20000, r.ops_per_s * 20000}, double(m.size() + 2),
        "frame");
  }
  std::string big(1 << 20, 'a');
  std::string wire;
  ws::encode_frame(wire, ws::kText, big, true, 0x12345678);
  if (want("ws decode 1 MiB masked frame")) {
    auto r = measure([&](size_t n) {
      for (size_t it = 0; it < n; it++) {
        ws::Decoder d;
        d.feed(reinterpret_cast<const uint8_t*>(wire.data()), wire.size(), [&](auto& msg) { keep(msg); });
      }
    });
    row("ws decode 1 MiB masked frame", r, double(big.size()), "frame");
  }
  if (want("ws encode+mask client frame (60 B)")) {
    std::string o;
    auto r = measure([&](size_t n) {
      for (size_t it = 0; it < n; it++) {
        o.clear();
        ws::encode_frame(o, ws::kText, m, true, uint32_t(it));
        keep(o);
      }
    });
    row("ws encode+mask client frame (60 B)", r, double(m.size()), "frame");
  }
}

void bench_client() {
  // State updates as the UI thread sees them (already parsed).
  if (want("client: m to 100-person room")) {
    MppClient c;
    NullListener L;
    c.set_listener(&L);
    Parser p;
    std::vector<ServerMsg> v;
    p.parse(ch_msg(100), v);
    c.inject(std::move(v), 0);
    std::vector<std::string> ids;
    for (auto& up : c.participants()) ids.push_back(up->id);
    std::vector<ServerMsg> batch;
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n;) {
        batch.clear();
        for (int k = 0; k < 256 && i < n; k++, i++) {
          MsgMouse mm;
          mm.id = ids[i % ids.size()];
          mm.x = float(i % 100);
          mm.y = 3;
          batch.emplace_back(std::move(mm));
        }
        c.inject(std::move(batch), 0);
      }
    });
    row("client: m to 100-person room", r, 0, "msg");
  }
  if (want("client: n (20 notes) dispatch")) {
    MppClient c;
    NullListener L;
    c.set_listener(&L);
    Parser p;
    std::vector<ServerMsg> v;
    p.parse(ch_msg(50), v);
    c.inject(std::move(v), 1e12);
    const std::string id = c.participants()[3]->id;
    std::vector<ServerMsg> proto;
    p.parse(note_msg(20), proto);
    std::get<MsgNotes>(proto[0]).p = id;
    std::get<MsgNotes>(proto[0]).t = 1e12;
    std::vector<ServerMsg> batch;
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n;) {
        batch.clear();
        for (int k = 0; k < 64 && i < n; k++, i++) batch.push_back(proto[0]);
        c.inject(std::move(batch), 1e12);
      }
    });
    row("client: n (20 notes) dispatch", r, 0, "msg");
  }
  if (want("client: ch replace 200 participants")) {
    Parser p;
    std::vector<ServerMsg> a, b;
    p.parse(ch_msg(200), a);
    p.parse(ch_msg(200), b);
    MppClient c;
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) {
        std::vector<ServerMsg> v{(i & 1) ? a[0] : b[0]};
        c.inject(std::move(v), 0);
      }
    });
    row("client: ch replace 200 participants", r, 0, "msg");
  }
  if (want("pipeline: parse+dispatch mixed stream")) {
    // 60% cursor, 30% notes, 5% chat, 5% time
    std::vector<std::string> payloads;
    for (int i = 0; i < 2000; i++) {
      int k = int(rng() % 100);
      payloads.push_back(k < 60 ? mouse_msg() : k < 90 ? note_msg(8) : k < 95 ? chat_msg() : "[{\"m\":\"t\",\"t\":1}]");
    }
    size_t bytes = 0;
    for (auto& s : payloads) bytes += s.size();
    MppClient c;
    NullListener L;
    c.set_listener(&L);
    Parser p;
    std::vector<ServerMsg> v;
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) {
        v.clear();
        p.parse(payloads[i % payloads.size()], v);
        c.inject(std::move(v), 0);
      }
    });
    row("pipeline: parse+dispatch mixed stream", r, double(bytes) / double(payloads.size()), "msg");
  }
}

void bench_synth() {
  PianoBank bank;
  if (want("bank generate")) {
    PianoBank b1;
    b1.generate(48000, 1);
    std::printf("%-44s %10.1f ms (1 thread)\n", "bank generate 88 keys @48k", b1.generate_ms());
    bank.generate(48000, 0);
    std::printf("%-44s %10.1f ms (%u threads), %.1f MiB\n", "bank generate 88 keys @48k", bank.generate_ms(),
                std::thread::hardware_concurrency(), double(bank.bytes()) / 1048576.0);
  } else {
    bank.generate(48000, 0);
  }
  if (!want("synth")) return;
  constexpr int kBlock = 256;
  std::vector<float> buf(2 * kBlock);
  const double block_ns = kBlock * 1e9 / 48000;
  std::printf("%-44s %10s %10s %10s\n", "synth render 256-frame block", "us/block", "DSP load", "x realtime");
  for (int voices : {1, 16, 64, 128, 256, 512, 1024}) {
    Synth s(48000, voices);
    s.set_bank(&bank);
    double t = 0;
    int key = 0;
    auto refill = [&] {  // keep `voices` held notes sounding
      while (int(s.stats().voices.load()) < voices) {
        for (int i = 0; i < voices; i++) s.post(0, {0, uint32_t(i), uint8_t(key++ % 88), SynthEvent::On, 0.8f});
        s.render(buf.data(), kBlock, t);
        t += kBlock * 1000.0 / 48000;
        if (s.stats().voices.load() == 0) break;
      }
    };
    refill();
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) {
        s.render(buf.data(), kBlock, t);
        t += kBlock * 1000.0 / 48000;
        keep(buf);
        if ((i & 63) == 0) refill();
      }
    });
    char name[64];
    std::snprintf(name, sizeof name, "  %4d voices", voices);
    std::printf("%-44s %10.2f %9.2f%% %10.0f\n", name, r.ns_per_op / 1000, r.ns_per_op / block_ns * 100,
                block_ns / r.ns_per_op);
  }
  // event storm: 10k note-ons scheduled across one second
  Synth s(48000, 384);
  s.set_bank(&bank);
  auto t0 = clk::now();
  double tt = 0;
  for (int b = 0; b < 188; b++) {  // ~1 s of audio
    for (int i = 0; i < 54; i++) s.post(0, {tt + i * 0.1, uint32_t(i), uint8_t(rng() % 88), SynthEvent::On, 0.7f});
    s.render(buf.data(), kBlock, tt);
    tt += kBlock * 1000.0 / 48000;
  }
  const double el = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
  std::printf("%-44s %10.1f ms for 1 s audio (%.1f%% DSP), steals=%llu peak=%u\n", "synth 10k note-ons/s storm", el,
              el / 10.0, (unsigned long long)s.stats().steals.load(), s.stats().peak_voices.load());
}

// ------------------------------------------------------------------ sf2
// Dominant frequency of a mono signal by autocorrelation (50..2000 Hz).
double pitch_hz(const std::vector<float>& x, int sr) {
  // normalized autocorrelation; first strong peak, refined with a parabola
  const int lo = sr / 2000, hi = sr / 50;
  std::vector<double> c(size_t(hi + 2), 0);
  for (int lag = lo - 1; lag <= hi + 1; lag++) {
    double acc = 0, e0 = 0, e1 = 0;
    for (size_t i = 0; i + size_t(lag) < x.size(); i++) {
      acc += double(x[i]) * x[i + size_t(lag)];
      e0 += double(x[i]) * x[i];
      e1 += double(x[i + size_t(lag)]) * x[i + size_t(lag)];
    }
    c[size_t(lag)] = acc / std::sqrt(e0 * e1 + 1e-30);
  }
  double top = 0;
  for (int lag = lo; lag <= hi; lag++) top = std::max(top, c[size_t(lag)]);
  for (int lag = lo; lag <= hi; lag++) {
    const double a = c[size_t(lag) - 1], b = c[size_t(lag)], d = c[size_t(lag) + 1];
    if (b >= 0.9 * top && b >= a && b >= d) {
      const double den = a - 2 * b + d;
      const double off = den != 0 ? 0.5 * (a - d) / den : 0;
      return double(sr) / (lag + off);
    }
  }
  return 0;
}

int sf2_bench(const char* path) {
  auto sf = std::make_shared<SoundFont>();
  auto t0 = clk::now();
  if (!sf->load(path)) {
    std::fprintf(stderr, "load failed: %s\n", sf->error().c_str());
    return 1;
  }
  const double load_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
  size_t zones = 0;
  for (auto& p : sf->presets()) zones += p.zones.size();
  std::printf("%-44s %10.1f ms, %zu presets, %zu zones, %.1f MiB\n", "sf2 load", load_ms, sf->presets().size(), zones,
              double(sf->bytes()) / 1048576.0);
  Instrument inst{sf, &sf->presets()[size_t(sf->find_preset(0, 0))], sf->name()};
  constexpr int kBlock = 256, kSr = 48000;
  std::vector<float> buf(2 * kBlock);
  // pitch check: A4 (key 48 = MIDI 69) should be ~440 Hz
  {
    Synth s(kSr, 64);
    s.set_instrument(&inst);
    s.post(0, {0, 1, 48, SynthEvent::On, 0.8f});
    std::vector<float> mono;
    double t = 0, peak = 0;
    for (int b = 0; b < 60; b++) {
      s.render(buf.data(), kBlock, t);
      t += kBlock * 1000.0 / kSr;
      for (int i = 0; i < kBlock; i++) {
        const float m = buf[2 * size_t(i)] + buf[2 * size_t(i) + 1];
        if (b >= 10) mono.push_back(m);
        peak = std::max(peak, double(std::fabs(m)));
      }
    }
    std::printf("%-44s %10.1f Hz (expect 440), peak %.2f\n", "sf2 A4 pitch", pitch_hz(mono, kSr), peak);
  }
  std::printf("%-44s %10s %10s %10s\n", "sf2 render 256-frame block", "us/block", "DSP load", "x realtime");
  const double block_ns = kBlock * 1e9 / kSr;
  for (int voices : {16, 128, 256, 512, 1024}) {
    Synth s(kSr, voices);
    s.set_instrument(&inst);
    double t = 0;
    int key = 0;
    auto refill = [&] {
      for (int tries = 0; tries < 8 && int(s.stats().voices.load()) < voices; tries++) {
        for (int i = int(s.stats().voices.load()); i < voices; i++)
          s.post(0, {0, uint32_t(i), uint8_t(key++ % 88), SynthEvent::On, 0.8f});
        s.render(buf.data(), kBlock, t);
        t += kBlock * 1000.0 / kSr;
      }
    };
    refill();
    auto r = measure([&](size_t n) {
      for (size_t i = 0; i < n; i++) {
        s.render(buf.data(), kBlock, t);
        t += kBlock * 1000.0 / kSr;
        keep(buf);
        if ((i & 15) == 0) refill();
      }
    });
    char name[64];
    std::snprintf(name, sizeof name, "  %4d voices (avg %u sounding)", voices, s.stats().voices.load());
    std::printf("%-44s %10.2f %9.2f%% %10.0f\n", name, r.ns_per_op / 1000, r.ns_per_op / block_ns * 100,
                block_ns / r.ns_per_op);
  }
  return 0;
}

// ------------------------------------------------------------------ net
int net(const char* url, double secs, double hz) {
  MppClient c;
  NullListener L;
  c.set_listener(&L);
  MppClient::Options o;
  o.url = url;
  o.origin = "";
  o.room = "lobby";
  c.connect(o);
  const double t0 = Clock::ms();
  const auto period = std::chrono::duration<double, std::milli>(1000.0 / hz);
  std::vector<double> update_us;
  double connected_at = 0;
  while (Clock::ms() - t0 < secs * 1000) {
    auto a = clk::now();
    c.update(Clock::ms());
    update_us.push_back(std::chrono::duration<double, std::micro>(clk::now() - a).count());
    if (!connected_at && c.status() == MppClient::Status::Connected) connected_at = Clock::ms();
    std::this_thread::sleep_until(a + period);
  }
  const auto& st = c.stats();
  const auto& ns = c.net_stats();
  std::sort(update_us.begin(), update_us.end());
  const double el = (Clock::ms() - (connected_at ? connected_at : t0)) / 1000;
  std::printf(
      "{\"connected\": %s, \"seconds\": %.2f, \"msgs\": %llu, \"msgs_per_s\": %.0f, \"notes_per_s\": %.0f, "
      "\"mouse_per_s\": %.0f, \"MiB_in\": %.2f, \"parse_us_per_payload\": %.2f, \"queue_lat_ms_avg\": %.2f, "
      "\"queue_lat_ms_max\": %.2f, \"note_age_ms_avg\": %.2f, \"note_age_ms_max\": %.2f, "
      "\"update_us_p50\": %.1f, \"update_us_p99\": %.1f, \"update_us_max\": %.1f, \"participants\": %zu}\n",
      connected_at ? "true" : "false", el, (unsigned long long)st.msgs, double(st.msgs) / el, double(st.notes_in) / el,
      double(st.mouse_in) / el, double(ns.bytes_in.load()) / 1048576.0,
      st.payloads ? double(st.parse_ns) / double(st.payloads) / 1000 : 0,
      st.queue_lat_n ? st.queue_lat_sum_ms / double(st.queue_lat_n) : 0, st.queue_lat_max_ms,
      st.note_age_n ? st.note_age_sum_ms / double(st.note_age_n) : 0, st.note_age_max_ms,
      update_us[update_us.size() / 2], update_us[update_us.size() * 99 / 100], update_us.back(), c.participants().size());
  c.go_offline();
  return connected_at ? 0 : 1;
}

}  // namespace

// Handshake-only probe: TLS + websocket upgrade, print the first server
// message, close. Never sends "hi", so no participant is created.
int probe(const char* url, const char* origin) {
  WsClient ws;
  std::mutex mu;
  std::condition_variable cv;
  std::string first, close_reason;
  bool opened = false, done = false;
  WsClient::Config cfg;
  cfg.url = url;
  cfg.origin = origin;
  WsClient::Handlers h;
  h.on_open = [&] {
    std::lock_guard lk(mu);
    opened = true;
  };
  h.on_text = [&](std::string_view t) {
    std::lock_guard lk(mu);
    if (first.empty()) first = std::string(t.substr(0, 200));
    done = true;
    cv.notify_all();
  };
  h.on_close = [&](int code, const std::string& r) {
    std::lock_guard lk(mu);
    close_reason = std::to_string(code) + " " + r;
    done = true;
    cv.notify_all();
  };
  const double t0 = Clock::ms();
  ws.start(cfg, h);
  {
    std::unique_lock lk(mu);
    cv.wait_for(lk, std::chrono::seconds(8), [&] { return done; });
  }
  std::printf("opened=%d after %.0f ms\nfirst message: %s\nclose: %s\n", opened, Clock::ms() - t0,
              first.empty() ? "(none)" : first.c_str(), close_reason.empty() ? "(still open)" : close_reason.c_str());
  ws.stop();
  return opened ? 0 : 1;
}

int main(int argc, char** argv) {
  if (argc >= 3 && std::string(argv[1]) == "sf2") return sf2_bench(argv[2]);
  if (argc >= 3 && std::string(argv[1]) == "probe") return probe(argv[2], argc > 3 ? argv[3] : "");
  if (argc >= 4 && std::string(argv[1]) == "net") return net(argv[2], std::atof(argv[3]), argc > 4 ? std::atof(argv[4]) : 1000);
  if (argc >= 3 && std::string(argv[1]) == "micro") g_filter = argv[2];
  std::printf("== protocol ==\n");
  bench_parse();
  bench_write();
  std::printf("== websocket ==\n");
  bench_ws();
  std::printf("== client state ==\n");
  bench_client();
  std::printf("== synth ==\n");
  bench_synth();
  return 0;
}
