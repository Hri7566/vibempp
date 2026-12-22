// Unit tests for the window-less core: protocol, framing, client state,
// quota, synth. Run: ./build/unit_tests
#include <simdjson.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <random>
#include <thread>

#include "audio/synth.h"
#include "core/client.h"
#include "app/chat_format.h"
#include "app/drawboard.h"
#include "app/line_edit.h"
#include "audio/sf2.h"
#include "core/note_quota.h"
#include "net/url.h"
#include "net/ws_frame.h"
#include "proto/notes.h"
#include "proto/parser.h"
#include "proto/writer.h"
#include "util/color.h"
#include "util/spsc.h"

using namespace mpp;
using Catch::Approx;

// ---------------------------------------------------------------- notes
TEST_CASE("note names round trip for all 88 keys") {
  REQUIRE(kKeyNames[0] == "a-1");
  REQUIRE(kKeyNames[3] == "c0");
  REQUIRE(kKeyNames[87] == "c7");
  for (int i = 0; i < kNumKeys; i++) REQUIRE(note_index(kKeyNames[i]) == i);
}

TEST_CASE("invalid note names are rejected") {
  for (auto bad : {"", "a", "h1", "cs-1", "c-1", "c8", "c7s", "ds7", "bs2", "es3", "a--1", "c10", "C4", "cs"})
    CHECK(note_index(bad) == -1);
}

TEST_CASE("black key layout matches a piano") {
  int black = 0;
  for (int i = 0; i < kNumKeys; i++) black += is_black_key(i);
  REQUIRE(black == 36);
  CHECK(is_black_key(note_index("as-1")));
  CHECK_FALSE(is_black_key(note_index("e3")));
  CHECK(key_frequency(48) == Approx(440.f).epsilon(1e-4));  // a3 in MPP naming = A4
}

// ---------------------------------------------------------------- colors / url
TEST_CASE("hex colors") {
  Rgba c;
  REQUIRE(parse_hex_color("#ff8ff9", c));
  CHECK(c == Rgba{0xff, 0x8f, 0xf9, 255});
  REQUIRE(parse_hex_color("#a00", c));
  CHECK(c == Rgba{0xaa, 0, 0, 255});
  CHECK_FALSE(parse_hex_color("#gg0000", c));
  CHECK_FALSE(parse_hex_color("#12345", c));
  CHECK(to_hex({1, 2, 255, 255}) == "#0102ff");
}

TEST_CASE("url parsing") {
  auto u = parse_url("wss://backend.multiplayerpiano.net");
  REQUIRE(u);
  CHECK(u->tls);
  CHECK(u->host == "backend.multiplayerpiano.net");
  CHECK(u->port == "443");
  CHECK(u->path == "/");
  u = parse_url("ws://127.0.0.1:8443/ws?x=1");
  REQUIRE(u);
  CHECK_FALSE(u->tls);
  CHECK(u->port == "8443");
  CHECK(u->path == "/ws?x=1");
  u = parse_url("ws://[::1]:9000");
  REQUIRE(u);
  CHECK(u->host == "::1");
  CHECK(u->port == "9000");
  CHECK_FALSE(parse_url("ftp://x"));
  CHECK_FALSE(parse_url("ws://:80"));
  CHECK_FALSE(parse_url("ws://host:abc"));
}

// ---------------------------------------------------------------- websocket framing
TEST_CASE("ws frame encode/decode round trip across sizes and masks") {
  std::mt19937 rng(1);
  for (size_t len : {0, 1, 7, 125, 126, 127, 1000, 65535, 65536, 200000}) {
    std::string payload(len, '\0');
    for (auto& ch : payload) ch = char(rng());
    for (bool mask : {false, true}) {
      std::string wire;
      ws::encode_frame(wire, ws::kText, payload, mask, rng());
      ws::Decoder d;
      int got = 0;
      // feed in random chunk sizes to exercise partial headers/payloads
      size_t off = 0;
      while (off < wire.size()) {
        size_t n = std::min(wire.size() - off, size_t(1 + rng() % 977));
        REQUIRE(d.feed(reinterpret_cast<uint8_t*>(wire.data() + off), n, [&](const ws::Decoder::Message& m) {
          CHECK(m.opcode == ws::kText);
          CHECK(m.payload == payload);
          got++;
        }));
        off += n;
      }
      CHECK(got == 1);
    }
  }
}

TEST_CASE("ws fragmentation with interleaved ping") {
  std::string wire;
  ws::encode_frame(wire, ws::kText, "hel", false, 0, false);
  ws::encode_frame(wire, ws::kPing, "p", false, 0, true);
  ws::encode_frame(wire, ws::kCont, "lo", false, 0, true);
  ws::Decoder d;
  std::vector<std::pair<int, std::string>> got;
  REQUIRE(d.feed(reinterpret_cast<uint8_t*>(wire.data()), wire.size(),
                 [&](auto& m) { got.emplace_back(m.opcode, std::string(m.payload)); }));
  REQUIRE(got.size() == 2);
  CHECK(got[0] == std::pair<int, std::string>{ws::kPing, "p"});
  CHECK(got[1] == std::pair<int, std::string>{ws::kText, "hello"});
}

TEST_CASE("ws protocol errors are detected") {
  ws::Decoder d;
  auto sink = [](auto&) {};
  uint8_t rsv[] = {0xC1, 0x00};  // RSV1 set
  CHECK_FALSE(d.feed(rsv, 2, sink));
  ws::Decoder d2;
  uint8_t cont[] = {0x80, 0x00};  // continuation without start
  CHECK_FALSE(d2.feed(cont, 2, sink));
  ws::Decoder d3;
  uint8_t bigping[] = {0x89, 126, 0, 200};  // control frame > 125
  CHECK_FALSE(d3.feed(bigping, 4, sink));
  ws::Decoder d4(100);
  std::string w;
  ws::encode_frame(w, ws::kText, std::string(101, 'x'), false, 0);
  CHECK_FALSE(d4.feed(reinterpret_cast<uint8_t*>(w.data()), w.size(), sink));
}

TEST_CASE("mask is an involution at any offset") {
  std::string s = "The quick brown fox jumps over the lazy dog";
  std::string t = s;
  auto* p = reinterpret_cast<uint8_t*>(t.data());
  ws::apply_mask(p, 5, 0xdeadbeef, 0);
  ws::apply_mask(p + 5, t.size() - 5, 0xdeadbeef, 5);
  CHECK(t != s);
  ws::apply_mask(p, t.size(), 0xdeadbeef, 0);
  CHECK(t == s);
}

// ---------------------------------------------------------------- parser
TEST_CASE("parse documented server messages") {
  Parser p;
  std::vector<ServerMsg> out;
  REQUIRE(p.parse(R"([{"m":"hi","t":1627968429598,"u":{"_id":"abc","name":"Lapis","color":"#ff8ff9"},
    "permissions":{"clearChat":true,"vanish":false},"token":"tok","motd":"hey"},
    {"m":"ch","p":"abc","ch":{"_id":"lobby","count":2,"settings":{"lobby":true,"limit":"20","color":"#73b3cc",
      "color2":"#273546","chat":"false","crownsolo":false},"crown":{"userId":"u2","time":5,"startPos":{"x":1,"y":2},
      "endPos":{"x":"3","y":4}}},
     "ppl":[{"_id":"abc","id":"abc","name":"Lapis","color":"#ff8ff9","x":"50.5","y":50,"tag":{"text":"OWNER","color":"#a00"}},
            {"_id":"u2","name":"Anon","color":"#123456"}]},
    {"m":"n","t":100,"p":"u2","n":[{"n":"c3","v":0.75},{"n":"c3","d":100,"s":1},{"n":"zz"},{"n":"a-1","v":"0.3"},{"n":"b-1","v":7}]},
    {"m":"m","id":"u2","x":"12.5","y":"99"},
    {"m":"a","t":1,"a":"test","id":"9ad7","r":"0000","p":{"_id":"u2","id":"u2","name":"Anon","color":"#123456"}},
    {"m":"dm","t":2,"a":"psst","sender":{"_id":"u2","name":"Anon","color":"#123456"},"recipient":{"_id":"abc","name":"Lapis"}},
    {"m":"t","t":555,"e":444},
    {"m":"ls","c":true,"u":[{"_id":"r1","count":3,"settings":{"visible":true,"limit":50}}]},
    {"m":"nq","allowance":200,"max":600,"maxHistLen":3},
    {"m":"notification","title":"Hi","html":"<b>bold</b> &amp; <br>more","duration":7000},
    {"m":"b","code":"~return 1"},
    {"m":"custom","p":"u2","data":{"a":[1,2]}},
    {"m":"bye","p":"u2"},
    {"m":"weird"},
    {"nom":1}, 5, "x"
  ])",
                  out));
  REQUIRE(out.size() == 14);

  auto& hi = std::get<MsgHi>(out[0]);
  CHECK(hi.t == 1627968429598.0);
  CHECK(hi.user.name == "Lapis");
  CHECK(hi.user.id == "abc");  // falls back to _id
  CHECK(hi.token == "tok");
  REQUIRE(hi.permissions.size() == 1);
  CHECK(hi.permissions[0] == "clearChat");

  auto& ch = std::get<MsgCh>(out[1]);
  CHECK(ch.p == "abc");
  CHECK(ch.ch.id == "lobby");
  CHECK(ch.ch.settings.lobby);
  CHECK(ch.ch.settings.limit == 20);
  CHECK_FALSE(ch.ch.settings.chat);  // string "false"
  CHECK(ch.ch.settings.color2 == "#273546");
  CHECK(ch.ch.crown.present);
  CHECK(ch.ch.crown.participant_id.empty());  // dropped crown
  CHECK(ch.ch.crown.end_x == 3.f);
  REQUIRE(ch.ppl.size() == 2);
  CHECK(ch.ppl[0].x == Approx(50.5));
  CHECK(ch.ppl[0].has_tag);
  CHECK(ch.ppl[0].tag.text == "OWNER");
  CHECK(ch.ppl[1].id == "u2");
  CHECK_FALSE(ch.ppl[1].has_xy);

  auto& n = std::get<MsgNotes>(out[2]);
  REQUIRE(n.n.size() == 4);  // "zz" skipped
  CHECK(n.n[0].key == note_index("c3"));
  CHECK(n.n[0].vel == Approx(0.75));
  CHECK(n.n[1].stop);
  CHECK(n.n[1].delay_ms == 100);
  CHECK(n.n[2].vel == Approx(0.3));
  CHECK(n.n[3].vel == 1.f);  // clamped

  auto& m = std::get<MsgMouse>(out[3]);
  CHECK(m.x == Approx(12.5));
  CHECK(m.y == 99.f);

  auto& a = std::get<MsgChat>(out[4]);
  CHECK(a.msg.text == "test");
  CHECK(a.msg.reply_to == "0000");
  CHECK(a.msg.p.name == "Anon");
  auto& dm = std::get<MsgChat>(out[5]);
  CHECK(dm.msg.dm);
  CHECK(dm.msg.p.name == "Anon");
  CHECK(dm.msg.recipient.name == "Lapis");

  auto& t = std::get<MsgTime>(out[6]);
  CHECK(t.has_e);
  CHECK(t.e == 444);
  auto& ls = std::get<MsgLs>(out[7]);
  CHECK(ls.complete);
  REQUIRE(ls.u.size() == 1);
  CHECK(ls.u[0].count == 3);
  CHECK(std::get<MsgNq>(out[8]).max == 600);
  auto& nt = std::get<MsgNotification>(out[9]);
  CHECK(nt.text == "bold & more");
  CHECK(nt.duration == 7000);
  CHECK(std::get<MsgBotChallenge>(out[10]).code == "~return 1");
  CHECK(std::get<MsgCustom>(out[11]).data_json == R"({"a":[1,2]})");
  CHECK(std::get<MsgBye>(out[12]).p == "u2");
  CHECK(std::get<MsgUnknown>(out[13]).m == "weird");
}

TEST_CASE("parser rejects non-arrays and survives garbage") {
  Parser p;
  std::vector<ServerMsg> out;
  CHECK_FALSE(p.parse("{}", out));
  CHECK_FALSE(p.parse("[", out));
  CHECK_FALSE(p.parse("", out));
  CHECK(p.parse("[]", out));
  CHECK(p.parse(R"([{"m":"n","n":5},{"m":"ch","ch":[],"ppl":{}},{"m":"p"}])", out));
}

// ---------------------------------------------------------------- writer
static simdjson::dom::element reparse(simdjson::dom::parser& p, const std::string& s) {
  simdjson::dom::element e = p.parse(s);
  return e.at(0);
}

TEST_CASE("writer output is valid JSON that round-trips") {
  simdjson::dom::parser jp;
  std::string evil = "quote\" back\\ nl\n tab\t ctl\x01 uni😀 ünï";
  auto e = reparse(jp, out::chat(evil, "r1"));
  CHECK(std::string_view(e["m"]) == "a");
  CHECK(std::string_view(e["message"]) == evil);
  CHECK(std::string_view(e["reply_to"]) == "r1");

  const auto c3 = uint8_t(note_index("c3"));
  out::OutNote notes[] = {{c3, false, 0.5f, 0}, {c3, true, 0, 120}};
  e = reparse(jp, out::notes(1627971516894.4, notes, 2));
  CHECK(int64_t(e["t"]) == 1627971516894);
  auto arr = simdjson::dom::array(e["n"]);
  REQUIRE(arr.size() == 2);
  CHECK(std::string_view(arr.at(0)["n"]) == "c3");
  CHECK(double(arr.at(0)["v"]) == 0.5);
  CHECK(int64_t(arr.at(1)["d"]) == 120);
  CHECK(int64_t(arr.at(1)["s"]) == 1);

  e = reparse(jp, out::mouse(12.345f, 50));
  CHECK(double(e["x"]) == Approx(12.35).margin(0.006));
  CHECK(int64_t(e["y"]) == 50);

  ChannelSettings s;
  s.color = "#123456";
  s.color2 = "#000000";
  s.visible = false;
  s.has_limit = true;
  s.limit = 10;
  e = reparse(jp, out::chset(s));
  CHECK(bool(e["set"]["visible"]) == false);
  CHECK(std::string_view(e["set"]["color2"]) == "#000000");
  CHECK(int64_t(e["set"]["limit"]) == 10);
  CHECK(std::string_view(e["set"]["no cussing"].type() == simdjson::dom::element_type::BOOL ? "ok" : "no") ==
        "ok");

  CHECK(out::hi("") == R"([{"m":"hi"}])");
  CHECK(out::hi("abc") == R"([{"m":"hi","token":"abc"}])");
  CHECK(out::custom(R"({"m":"hat_query"})", "abc") ==
        R"([{"m":"custom","data":{"m":"hat_query"},"target":{"mode":"id","id":"abc"}}])");
  CHECK(out::custom(R"({"m":"hat_change","hat":"tophat"})", "") ==
        R"([{"m":"custom","data":{"m":"hat_change","hat":"tophat"},"target":{"mode":"subscribed"}}])");
  CHECK(out::hi_discord("x\"y") == R"([{"m":"hi","login":{"type":"discord","code":"x\"y"}}])");
  CHECK(out::chown("") == R"([{"m":"chown"}])");
  CHECK(out::userset("Bob", "") == R"([{"m":"userset","set":{"name":"Bob"}}])");
  CHECK(out::simple("+ls") == R"([{"m":"+ls"}])");
}

TEST_CASE("number formatting") {
  std::string s;
  out::number_into(s, 0.1 + 0.2);
  CHECK(s == "0.3");
  s.clear();
  out::number_into(s, NAN);
  CHECK(s == "0");
  s.clear();
  out::number_into(s, -5);
  CHECK(s == "-5");
}

// ---------------------------------------------------------------- note quota
TEST_CASE("note quota matches MPP semantics") {
  NoteQuota q;
  q.set_params(NoteQuota::kLobby);
  CHECK(q.points() == 600);
  int ok = 0;
  while (q.spend(1)) ok++;
  CHECK(ok == 600);
  q.tick();  // +200
  CHECK(q.points() == 200);
  // history now contains a 0, but sum > 0 so cost stays 1
  CHECK(q.spend(1));
  // drain completely for several ticks -> history all zero -> cost * allowance
  while (q.spend(1)) {
  }
  NoteQuota z;
  z.set_params({10, 10, 3});
  while (z.spend(1)) {
  }
  for (int i = 0; i < 3; i++) {
    z.tick();
    while (z.spend(1)) {
    }
  }
  z.tick();  // history = [0,0,0], points = 10
  CHECK(z.points() == 10);
  CHECK(z.spend(1));  // empty history: costs allowance (10) -> allowed exactly
  CHECK(z.points() == 0);
  CHECK_FALSE(z.spend(1));
  CHECK_FALSE(q.set_params(NoteQuota::kLobby));  // unchanged params
}

// ---------------------------------------------------------------- client state
struct RecListener : MppClient::Listener {
  struct N {
    int key;
    bool stop;
    double when;
    std::string who;
  };
  std::vector<N> notes;
  std::vector<std::string> chats;
  int channels = 0;
  bool last_remote = false;
  void on_note(const Participant* p, int key, float, bool stop, double when, bool remote) override {
    last_remote = remote;
    notes.push_back({key, stop, when, p ? p->name : ""});
  }
  void on_chat(const ChatLine& l) override { chats.push_back(l.text); }
  void on_channel() override { channels++; }
};

static std::vector<ServerMsg> parse(const char* json) {
  Parser p;
  std::vector<ServerMsg> v;
  REQUIRE(p.parse(json, v));
  return v;
}

TEST_CASE("client tracks participants, crown, chat and notes") {
  MppClient c;
  RecListener L;
  c.set_listener(&L);
  const double now = 1'000'000;
  c.inject(parse(R"([{"m":"ch","p":"me","ch":{"_id":"room","settings":{"crownsolo":true},
      "crown":{"participantId":"me","userId":"me"}},
      "ppl":[{"id":"me","_id":"me","name":"Me","color":"#ffffff"},{"id":"o","_id":"o","name":"Other","color":"#ff0000","x":10,"y":20}]}])"),
           now);
  CHECK(L.channels == 1);
  REQUIRE(c.participants().size() == 2);
  CHECK(c.own_id() == "me");
  CHECK(c.is_owner());
  CHECK(c.find("o")->color == Rgba{255, 0, 0, 255});

  // name change bumps version; tag removal handled
  uint32_t v0 = c.find("o")->version;
  c.inject(parse(R"([{"m":"p","id":"o","name":"Renamed","color":"#ff0000","tag":{"text":"BOT","color":"#55f"}}])"), now);
  CHECK(c.find("o")->name == "Renamed");
  CHECK(c.find("o")->has_tag);
  CHECK(c.find("o")->version > v0);
  c.inject(parse(R"([{"m":"p","id":"o","name":"Renamed","color":"#ff0000"}])"), now);
  CHECK_FALSE(c.find("o")->has_tag);

  // mouse
  c.inject(parse(R"([{"m":"m","id":"o","x":"55","y":"66"},{"m":"m","id":"ghost","x":1,"y":1}])"), now);
  CHECK(c.find("o")->x == 55.f);

  // notes are scheduled TIMING_TARGET ms after their server time
  c.inject(parse(R"([{"m":"t","t":1000000}])"), now);  // offset 0
  c.inject(parse(R"([{"m":"n","t":1000000,"p":"o","n":[{"n":"c4","v":0.5},{"n":"c4","d":50,"s":1}]}])"), now);
  REQUIRE(L.notes.size() == 2);
  CHECK(L.notes[0].when == Approx(now + 1000).margin(1));
  CHECK(L.notes[1].when == Approx(now + 1050).margin(1));
  CHECK(L.notes[1].stop);
  CHECK(L.notes[0].who == "Renamed");

  // notes too far in the future are dropped; late ones play immediately
  L.notes.clear();
  c.inject(parse(R"([{"m":"n","t":1020000,"p":"o","n":[{"n":"c4","v":0.5}]},
                     {"m":"n","t":900000,"p":"o","n":[{"n":"c4","v":0.5}]}])"),
           now);
  REQUIRE(L.notes.size() == 1);
  CHECK(L.notes[0].when == Approx(now).margin(1));

  // notes with our own id come from our other connections (same account):
  // the server never echoes our own, so these must play, flagged remote
  L.notes.clear();
  c.inject(parse(R"([{"m":"n","t":1000000,"p":"me","n":[{"n":"e4","v":0.5}]}])"), now);
  REQUIRE(L.notes.size() == 1);
  CHECK(L.last_remote);

  // DMs: sent, received, and between two others (admins see those)
  c.inject(parse(R"([{"m":"dm","id":"d1","t":1,"a":"x","sender":{"id":"me","_id":"me","name":"Me","color":"#ffffff"},"recipient":{"id":"o","_id":"o","name":"Other","color":"#ff0000"}},
                     {"m":"dm","id":"d2","t":1,"a":"y","sender":{"id":"o","_id":"o","name":"Other","color":"#ff0000"},"recipient":{"id":"me","_id":"me","name":"Me","color":"#ffffff"}},
                     {"m":"dm","id":"d3","t":1,"a":"z","sender":{"id":"o","_id":"o","name":"Other","color":"#ff0000"},"recipient":{"id":"q","_id":"q","name":"Third","color":"#00ff00"}}])"),
           now);
  {
    const auto& ch = c.chat();
    REQUIRE(ch.size() >= 3);
    const ChatLine &sent = ch[ch.size() - 3], &got = ch[ch.size() - 2], &other = ch.back();
    CHECK((sent.dm_outgoing && !sent.dm_others && sent.dm_other_name == "Other" && sent.dm_other_color == Rgba{255, 0, 0, 255}));
    CHECK((!got.dm_outgoing && !got.dm_others && got.dm_other_name == "Other"));
    CHECK((!other.dm_outgoing && other.dm_others && other.author_name == "Other" && other.dm_other_name == "Third"));
    CHECK(other.dm_other_user_id == "q");
    CHECK(other.dm_other_color == Rgba{0, 255, 0, 255});
  }

  // muting
  c.find_mut("o")->muted_notes = true;
  L.notes.clear();
  c.inject(parse(R"([{"m":"n","t":1000000,"p":"o","n":[{"n":"c4","v":0.5}]}])"), now);
  CHECK(L.notes.empty());

  // chat + history replacement
  c.inject(parse(R"([{"m":"a","a":"hello","p":{"id":"o","name":"Renamed","color":"#f00"}}])"), now);
  CHECK(c.chat().back().text == "hello");
  c.inject(parse(R"([{"m":"c","c":[{"m":"a","a":"old1","p":{"id":"x"}},{"m":"a","a":"old2","p":{"id":"x"}}]}])"), now);
  REQUIRE(c.chat().size() == 2);
  CHECK(c.chat().front().text == "old1");

  // ch without "o" removes them; bye on unknown id is harmless
  c.inject(parse(R"([{"m":"ch","ch":{"_id":"room","settings":{}},"ppl":[{"id":"me","name":"Me"}]},{"m":"bye","p":"nobody"}])"),
           now);
  CHECK(c.participants().size() == 1);
  CHECK(c.find("o") == nullptr);
  CHECK_FALSE(c.is_owner());  // crown not present in this ch

  // room list
  c.inject(parse(R"([{"m":"ls","c":true,"u":[{"_id":"a","count":1},{"_id":"b","count":2}]}])"), now);
  c.inject(parse(R"([{"m":"ls","c":false,"u":[{"_id":"b","count":5},{"_id":"c","count":1}]}])"), now);
  REQUIRE(c.rooms().size() == 3);
  CHECK(c.rooms()[1].count == 5);
}

TEST_CASE("chat history is bounded") {
  MppClient c;
  std::vector<ServerMsg> msgs;
  for (int i = 0; i < 2000; i++) {
    MsgChat m;
    m.msg.text = std::to_string(i);
    msgs.emplace_back(std::move(m));
  }
  c.inject(std::move(msgs), 0);
  CHECK(c.chat().size() == MppClient::kMaxChat);
  CHECK(c.chat().back().text == "1999");
}

TEST_CASE("local playing respects quota, sustain and crownsolo") {
  MppClient c;
  RecListener L;
  c.set_listener(&L);
  // offline: quota is huge, notes go to the listener only
  c.press(40, 0.5f);
  c.release(40);
  REQUIRE(L.notes.size() == 2);
  CHECK(L.notes[1].stop);
  L.notes.clear();
  c.set_sustain(true);
  c.press(41, 0.5f);
  c.release(41);
  CHECK(L.notes.size() == 1);  // release deferred while sustained
  c.set_sustain(false);
  CHECK(L.notes.size() == 2);
  CHECK(L.notes[1].stop);
  // out-of-range keys ignored
  c.press(-1, 1);
  c.press(88, 1);
  CHECK(L.notes.size() == 2);
}

// ---------------------------------------------------------------- spsc
TEST_CASE("spsc queue transfers every item in order across threads") {
  Spsc<uint64_t> q(1024);
  constexpr uint64_t N = 2'000'000;
  std::thread prod([&] {
    for (uint64_t i = 0; i < N; i++)
      while (!q.push(i)) std::this_thread::yield();
  });
  uint64_t expect = 0, v;
  while (expect < N)
    if (q.pop(v)) REQUIRE(v == expect++);
  prod.join();
  CHECK_FALSE(q.pop(v));
}

// ---------------------------------------------------------------- synth
TEST_CASE("synth renders bounded, finite audio and schedules events") {
  PianoBank bank;
  bank.generate(48000);
  REQUIRE(bank.ready());
  for (int k = 0; k < kNumKeys; k++) REQUIRE(bank.length(k) > 48000 / 2);
  Synth s(48000, 64);
  s.set_bank(&bank);
  std::vector<float> buf(2 * 512);
  const double t0 = 1000;
  // note scheduled 5.33 ms into the block (256 frames) must be silent before
  s.post(0, {t0 + 256 * 1000.0 / 48000, 1, 48, SynthEvent::On, 1.f});
  s.render(buf.data(), 512, t0);
  for (int i = 0; i < 256 * 2; i++) REQUIRE(buf[size_t(i)] == 0.f);
  float peak = 0;
  for (int i = 256 * 2; i < 512 * 2; i++) peak = std::max(peak, std::fabs(buf[size_t(i)]));
  CHECK(peak > 0.f);

  // flood: 500 simultaneous notes must stay within the voice budget and [-1,1]
  for (int i = 0; i < 500; i++) s.post(0, {0, uint32_t(i), uint8_t(i % 88), SynthEvent::On, 1.f});
  for (int b = 0; b < 50; b++) {
    s.render(buf.data(), 512, t0 + 20 + b * 10.7);
    for (float x : buf) {
      REQUIRE(std::isfinite(x));
      REQUIRE(std::fabs(x) <= 1.f);
    }
  }
  CHECK(s.stats().peak_voices.load() <= uint32_t(s.max_voices() + 64));
  CHECK(s.stats().steals.load() > 0);

  // all-off fades everything out
  s.post(0, {0, 0, 0, SynthEvent::AllOff, 0});
  for (int b = 0; b < 100; b++) s.render(buf.data(), 512, t0 + 1000 + b * 10.7);
  CHECK(s.stats().voices.load() == 0);
}

// ---------------------------------------------------------------- regressions found by fuzzing
TEST_CASE("hostile numeric fields are clamped (fuzzer regression)") {
  MppClient c;
  Parser p;
  std::vector<ServerMsg> v;
  REQUIRE(p.parse(R"([{"m":"nq","allowance":-5,"max":1e300,"maxHistLen":-1},
                      {"m":"nq","allowance":1,"max":2,"maxHistLen":99999999999},
                      {"m":"ch","ch":{"_id":"r","count":1e300,"settings":{"limit":-1e300}},
                       "ppl":[{"id":"a","x":1e300,"y":"nan"}]},
                      {"m":"m","id":"a","x":"inf","y":-1e308},
                      {"m":"n","t":1e308,"p":"a","n":[{"n":"c3","v":"nan","d":1e300}]}])",
                  v));
  c.inject(std::move(v), 0);  // must not throw / crash
  const Participant* a = c.find("a");
  REQUIRE(a);
  CHECK(std::isfinite(a->x));
  CHECK(std::isfinite(a->y));
  CHECK(c.quota().max() <= 300'000'000);
  CHECK(c.channel().settings.limit == 0);
}

TEST_CASE("line edit: caret, selection, words, clipboard-style ops", "[edit]") {
  using mpp::LineEdit;
  std::string s;
  LineEdit e;
  e.insert(s, "héllo wörld");
  REQUIRE(s == "héllo wörld");
  REQUIRE(e.caret == s.size());
  e.left(s, false, false);  // before 'd'
  e.backspace(s, false);    // removes 'l'
  REQUIRE(s == "héllo wörd");
  e.left(s, true, false);  // word start
  REQUIRE(s.substr(e.caret) == "wörd");
  e.right(s, false, true);
  e.right(s, false, true);  // select "wö" (multibyte)
  REQUIRE(e.selected(s) == "wö");
  e.insert(s, "W");
  REQUIRE(s == "héllo Wrd");
  e.select_all(s);
  REQUIRE(e.selected(s) == s);
  e.insert(s, "a\nb\tc\x01");
  REQUIRE(s == "a b c");
  e.move_to(0, false);
  e.del(s, true);
  REQUIRE(s == " b c");
  e.move_to(s.size(), false);
  e.backspace(s, true);
  REQUIRE(s == " b ");
  // clamp after external changes, never splitting a codepoint
  s = "ü";
  e.caret = e.anchor = 1;
  e.clamp(s);
  REQUIRE(e.caret == 0);
  s.clear();
  e.caret = 99;
  e.clamp(s);
  REQUIRE(e.caret == 0);
  // length cap does not split codepoints
  LineEdit small;
  small.max_bytes = 3;
  std::string t;
  small.insert(t, "aéé");
  REQUIRE(t == "aé");
}

namespace {
// Minimal SoundFont: one preset -> one instrument -> one looped sine sample.
std::vector<uint8_t> make_sf2(int loop_mode, int release_tc, int root, int sample_rate) {
  auto le16 = [](std::vector<uint8_t>& v, int x) {
    v.push_back(uint8_t(x & 0xff));
    v.push_back(uint8_t((x >> 8) & 0xff));
  };
  auto le32 = [](std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
  };
  auto name = [](std::vector<uint8_t>& v, const char* n, size_t len) {
    for (size_t i = 0; i < len; i++) v.push_back(i < std::strlen(n) ? uint8_t(n[i]) : 0);
  };
  auto chunk = [&](const char* id, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> c(id, id + 4);
    le32(c, uint32_t(body.size()));
    c.insert(c.end(), body.begin(), body.end());
    if (body.size() & 1) c.push_back(0);
    return c;
  };
  auto list = [&](const char* type, std::vector<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> body(type, type + 4);
    for (auto& p : parts) body.insert(body.end(), p.begin(), p.end());
    return chunk("LIST", body);
  };
  // 100 periods of 441 Hz at 44.1 kHz = 10000 samples; loop one period in the middle
  const int n = 10000;
  std::vector<uint8_t> smpl;
  for (int i = 0; i < n + 46; i++)
    le16(smpl, i < n ? int(std::lround(16000 * std::sin(2 * M_PI * 441.0 * i / 44100.0))) : 0);
  std::vector<uint8_t> phdr, pbag, pmod(10, 0), pgen, inst, ibag, imod(10, 0), igen, shdr;
  name(phdr, "Test", 20); le16(phdr, 0); le16(phdr, 0); le16(phdr, 0); le32(phdr, 0); le32(phdr, 0); le32(phdr, 0);
  name(phdr, "EOP", 20); le16(phdr, 0); le16(phdr, 0); le16(phdr, 1); le32(phdr, 0); le32(phdr, 0); le32(phdr, 0);
  le16(pbag, 0); le16(pbag, 0); le16(pbag, 1); le16(pbag, 0);
  le16(pgen, 41); le16(pgen, 0);  // instrument 0
  le16(pgen, 0); le16(pgen, 0);   // terminal
  name(inst, "TestInst", 20); le16(inst, 0);
  name(inst, "EOI", 20); le16(inst, 1);
  le16(ibag, 0); le16(ibag, 0); le16(ibag, 4); le16(ibag, 0);
  le16(igen, 54); le16(igen, loop_mode);
  le16(igen, 38); le16(igen, release_tc);
  le16(igen, 58); le16(igen, root);
  le16(igen, 53); le16(igen, 0);  // sampleID last
  le16(igen, 0); le16(igen, 0);
  name(shdr, "sine", 20); le32(shdr, 0); le32(shdr, n); le32(shdr, 4900); le32(shdr, 5000);
  le32(shdr, uint32_t(sample_rate)); shdr.push_back(69); shdr.push_back(0); le16(shdr, 0); le16(shdr, 1);
  name(shdr, "EOS", 20); for (int i = 0; i < 26; i++) shdr.push_back(0);
  std::vector<uint8_t> body{'s', 'f', 'b', 'k'};
  auto info = list("INFO", {chunk("INAM", {'U', 'n', 'i', 't', 0, 0})});
  auto sdta = list("sdta", {chunk("smpl", smpl)});
  auto pdta = list("pdta", {chunk("phdr", phdr), chunk("pbag", pbag), chunk("pmod", pmod), chunk("pgen", pgen),
                            chunk("inst", inst), chunk("ibag", ibag), chunk("imod", imod), chunk("igen", igen),
                            chunk("shdr", shdr)});
  for (auto* p : {&info, &sdta, &pdta}) body.insert(body.end(), p->begin(), p->end());
  return chunk("RIFF", body);
}

float block_rms(mpp::Synth& s, std::vector<float>& buf, double& t, int blocks) {
  double acc = 0;
  for (int b = 0; b < blocks; b++) {
    s.render(buf.data(), 256, t);
    t += 256 * 1000.0 / 48000;
    for (float x : buf) acc += double(x) * x;
  }
  return float(std::sqrt(acc / (double(blocks) * double(buf.size()))));
}
}  // namespace

TEST_CASE("sf2: parse, pitch, loop while held, release", "[sf2]") {
  using namespace mpp;
  auto bytes = make_sf2(1, -3986 /* 0.1 s */, 69, 44100);
  auto sf = std::make_shared<SoundFont>();
  REQUIRE(sf->parse(bytes.data(), bytes.size()));
  REQUIRE(sf->name() == "Unit");
  REQUIRE(sf->presets().size() == 1);
  const Sf2Preset& p = sf->presets()[0];
  REQUIRE(p.zones.size() == 1);
  REQUIRE(p.zones[0].loop_mode == 1);
  REQUIRE(p.zones[0].release == Catch::Approx(0.1).epsilon(0.01));
  REQUIRE(p.by_key[69].size() == 1);
  Instrument inst{sf, &p, "Unit"};
  Synth s(48000, 16);
  s.set_instrument(&inst);
  std::vector<float> buf(512);
  double t = 0;
  // A4 (key 48) at root 69 plays the sample at its own pitch; held for 2 s
  // (the sample itself is only 0.23 s long, so this needs the loop)
  s.post(0, {0, 7, 48, SynthEvent::On, 1.f});
  const float early = block_rms(s, buf, t, 20);
  REQUIRE(s.instrument_ack() == &inst);
  REQUIRE(early > 0.05f);
  block_rms(s, buf, t, 340);
  const float held = block_rms(s, buf, t, 20);
  REQUIRE(held > early * 0.8f);
  REQUIRE(s.stats().voices.load() == 1);
  s.post(0, {0, 7, 48, SynthEvent::Off, 0});
  block_rms(s, buf, t, 40);  // 0.21 s > release
  REQUIRE(s.stats().voices.load() == 0);
  // an octave up doubles the rate: unlooped sample ends in half the time
  auto once = make_sf2(0, -12000, 69, 44100);
  auto sf2 = std::make_shared<SoundFont>();
  REQUIRE(sf2->parse(once.data(), once.size()));
  Instrument inst2{sf2, &sf2->presets()[0], "x"};
  Synth s2(48000, 16);
  s2.set_instrument(&inst2);
  s2.post(0, {0, 1, 60, SynthEvent::On, 1.f});  // A5
  double t2 = 0;
  int blocks = 0;
  do {
    block_rms(s2, buf, t2, 1);
    blocks++;
  } while (s2.stats().voices.load() > 0 && blocks < 1000);
  // 10000 samples @44.1k, 2x speed -> 0.113 s -> ~21 blocks of 256 @48k
  REQUIRE(blocks >= 20);
  REQUIRE(blocks <= 23);
}

TEST_CASE("sf2: malformed input is rejected without crashing", "[sf2]") {
  using namespace mpp;
  auto good = make_sf2(1, 0, 60, 44100);
  std::mt19937 rng(7);
  SoundFont sf;
  REQUIRE_FALSE(sf.parse(good.data(), 10));
  for (int i = 0; i < 3000; i++) {
    auto b = good;
    const int flips = 1 + int(rng() % 8);
    for (int f = 0; f < flips; f++) b[rng() % b.size()] = uint8_t(rng());
    const size_t cut = rng() % 4 == 0 ? rng() % b.size() : b.size();
    sf.parse(b.data(), cut);  // must not crash; ASan run checks memory safety
    for (auto& p : sf.presets())
      for (auto& z : p.zones) {
        REQUIRE(z.start < z.end);
        REQUIRE(z.end <= sf.samples().size());
      }
  }
}

TEST_CASE("chat formatting: MPP.net markdown, links, mentions", "[chatfmt]") {
  using namespace mpp::chatfmt;
  namespace chatfmt = mpp::chatfmt;
  auto one = [](std::string_view s) {
    auto v = chatfmt::parse(s);
    REQUIRE(v.size() == 1);
    return v[0];
  };
  auto join = [](const std::vector<Span>& v) {
    std::string out;
    for (auto& s : v) out += s.text;
    return out;
  };
  REQUIRE(one("plain").style == 0);
  REQUIRE(one("**b**").style == kBold);
  REQUIRE(one("**b**").text == "b");
  REQUIRE(one("*i*").style == kItalic);
  REQUIRE(one("***bi***").style == (kBold | kItalic));
  REQUIRE(one("__u__").style == kUnderline);
  REQUIRE(one("___iu___").style == (kItalic | kUnderline));
  REQUIRE(one("~~s~~").style == kStrike);
  REQUIRE(one("`c`").style == kCode);
  REQUIRE(one("```c```").style == kCode);
  // code is not parsed further
  REQUIRE(one("`**x**`").text == "**x**");
  // nesting
  auto v = chatfmt::parse("||a **b** c||");
  REQUIRE(v.size() == 3);
  REQUIRE(v[1].style == (kSpoiler | kBold));
  REQUIRE(v[0].spoiler == 0);
  REQUIRE(v[1].spoiler == 0);
  // spoilers are numbered per message
  v = chatfmt::parse("||x|| and ||y||");
  REQUIRE(v[0].spoiler == 0);
  REQUIRE(v[2].spoiler == 1);
  // escape and empty content stay literal
  {  // custom (non-hex) ids are mentions only when the caller knows them
    const chatfmt::KnownId known = [](std::string_view id) { return id == "hri7566"; };
    auto m = chatfmt::parse("hi @hri7566, and @nobody", known);
    REQUIRE(m.size() == 3);
    REQUIRE(m[1].text == "@hri7566");
    REQUIRE(m[1].style == chatfmt::kMention);
    REQUIRE(m[1].ref == "hri7566");
    REQUIRE(m[2].text == ", and @nobody");
    REQUIRE(chatfmt::parse("mail me@hri7566", known).size() == 1);   // not at a word start
    REQUIRE(chatfmt::parse("@hri7566x", known).size() == 1);         // a different id
    REQUIRE(chatfmt::parse("hi @hri7566").size() == 1);              // no known_id: plain text
  }
  REQUIRE(join(chatfmt::parse("\\**x**")) == "**x**");
  REQUIRE(chatfmt::parse("\\**x**")[0].style == 0);
  REQUIRE(join(chatfmt::parse("** **")) == "** **");
  REQUIRE(chatfmt::parse("** **")[0].style == 0);
  // unmatched / multi-line
  REQUIRE(join(chatfmt::parse("2 * 3 = 6")) == "2 * 3 = 6");
  REQUIRE(chatfmt::parse("**a\nb**")[0].style == 0);
  // single underscore needs whitespace or end after the closer
  REQUIRE(chatfmt::parse("snake_case_name")[0].style == 0);
  REQUIRE(chatfmt::parse("_it_ word")[0].style == kItalic);
  // links
  v = chatfmt::parse("see https://example.com/a?b=1 now");
  REQUIRE(v.size() == 3);
  REQUIRE(v[1].style == kLink);
  REQUIRE(v[1].ref == "https://example.com/a?b=1");
  REQUIRE(chatfmt::parse("HTTP://X.ORG")[0].style == kLink);
  REQUIRE(chatfmt::parse("nothttps://x.org")[0].style == 0);
  REQUIRE(chatfmt::parse("**https://x.org**")[0].style == (kBold | kLink));
  // mentions
  const std::string id = "0123456789abcdef01234567";
  v = chatfmt::parse("hi @" + id + "!");
  REQUIRE(v.size() == 3);
  REQUIRE(v[1].style == kMention);
  REQUIRE(v[1].ref == id);
  REQUIRE(chatfmt::parse("@0123456789ABCDEF01234567")[0].style == 0);  // uppercase is not an id
  REQUIRE(is_id(id));
  REQUIRE_FALSE(is_id("xyz"));
  // round trip: text is never lost for unformatted input
  std::mt19937 rng(3);
  const char alphabet[] = "ab *_~|`\\@\nhttps:/.";
  for (int i = 0; i < 20000; i++) {
    std::string s;
    const int n = int(rng() % 24);
    for (int k = 0; k < n; k++) s += alphabet[rng() % (sizeof alphabet - 1)];
    for (auto& sp : chatfmt::parse(s)) {
      REQUIRE_FALSE(sp.text.empty());
      REQUIRE(((sp.style & kSpoiler) != 0) == (sp.spoiler >= 0));
    }
  }
}

// Stereo SoundFonts play each note as a left + right voice pair. Voice stealing
// must take the pair together, or the survivor plays hard-panned and the mix
// drifts to one side.
TEST_CASE("sf2: voice stealing keeps stereo pairs balanced", "[sf2]") {
  using namespace mpp;
  const char* home = std::getenv("HOME");
  const std::string path = std::string(home ? home : "") + "/Documents/MPPClassic.sf2";
  auto sf = std::make_shared<SoundFont>();
  if (!sf->load(path)) SKIP("MPPClassic.sf2 not found");
  const Sf2Preset& p = sf->presets()[0];
  Instrument inst{sf, &p, "classic"};
  // Under full polyphony, allocating a note's right half used to steal its own
  // just-started left half (a fresh voice's envelope is ~0, so it looked the
  // quietest): every new note then played right-only. Pairs must stay whole.
  Synth s(48000, 24);
  s.set_instrument(&inst);
  std::vector<float> buf(512);
  std::mt19937 rng(3);
  double t = 0;
  for (int i = 0; i < 200; i++) {
    s.post(0, {0, uint32_t(rng() % 4), uint8_t(rng() % 88), SynthEvent::On, 0.5f + 0.5f * float(rng() % 100) / 100.f});
    for (int b = 0; b < 3; b++) {  // > the 5 ms steal fade
      s.render(buf.data(), 256, t);
      t += 256 * 1000.0 / 48000;
    }
    INFO("note " << i << " voices " << s.stats().voices.load());
    REQUIRE(s.stats().voices.load() % 2 == 0);
  }
  REQUIRE(s.stats().steals.load() > 0);
}

TEST_CASE("challenge answers: mpp-server-dev2 basic, nothing else") {
  // mpp-server-dev2's BASIC_CHALLENGE_CODE (src/util/browserChallenge.ts)
  const std::string dev2 =
      "~if (typeof navigator === \"undefined\" || !navigator || typeof navigator.userAgent !== \"string\" || "
      "!navigator.userAgent) return \"bot\"; const bytes = new TextEncoder().encode(JSON.stringify([true, "
      "navigator.userAgent])); let binary = \"\"; for (const b of bytes) binary += String.fromCharCode(b); return btoa(binary);";
  REQUIRE(MppClient::answer_challenge(dev2, "") == "bot");  // native: no navigator.userAgent
  // web build: base64 of [true,"<ua>"] (JSON, UTF-8)
  REQUIRE(MppClient::answer_challenge(dev2, "Mozilla/5.0") == "W3RydWUsIk1vemlsbGEvNS4wIl0=");
  // unknown challenges (MPP.net's, anything else) are not answered
  REQUIRE(MppClient::answer_challenge("~return 1+1", "").empty());
  REQUIRE(MppClient::answer_challenge("", "Mozilla/5.0").empty());
  REQUIRE(out::hi("tok", "bot") == R"([{"m":"hi","token":"tok","code":"bot"}])");
  REQUIRE(out::hi("", "") == R"([{"m":"hi"}])");
}

TEST_CASE("drawboard: encode, decode and the board") {
  using namespace mpp::drawboard;
  Style st;
  st.r = 0x12, st.g = 0x34, st.b = 0x56, st.alpha = 1, st.width = 3, st.life_ms = 5000, st.fade_ms = 3000;
  Encoder enc;
  enc.start_chain(st, 0.1f, 0.2f, 1000);
  enc.continue_chain(0.3f, 0.4f, 7, 1000);
  enc.continue_chain(0.5f, 0.6f, 8, 1050);  // merges into the same op 4
  enc.line(st, 0, 0, 1, 1, 9, 1100);
  enc.clear_shapes({7}, 1200);
  const std::string bytes = enc.take();
  CHECK(enc.empty());
  CHECK(base64_decode(base64_encode(bytes)) == bytes);

  std::vector<Op> ops;
  REQUIRE(decode(bytes, ops));
  REQUIRE(ops.size() == 4);
  CHECK(ops[0].type == 3);
  CHECK(ops[0].shape.style.r == 0x12);
  CHECK(ops[0].shape.style.width == 3);
  CHECK(ops[1].type == 4);
  CHECK(ops[1].chain.size() == 2);
  CHECK(ops[2].type == 2);
  CHECK(ops[2].delay == 100);  // cumulative: 0, 0, 100, 200
  CHECK(ops[3].type == 1);
  CHECK(ops[3].delay == 200);

  Board b;
  for (const auto& op : ops) b.apply(op, "someone", false, 0);
  // the chain drew two lines (uuids 7, 8), then a line (9); op 1 removed 7
  REQUIRE(b.shapes().size() == 2);
  CHECK(b.shapes()[0].uuid == 8);
  CHECK(b.shapes()[0].pts[0] == Catch::Approx(0.3f).margin(1e-4));
  CHECK(b.shapes()[1].uuid == 9);
  // erasing touches only what passes within the radius
  auto gone = b.erase(0.9f, 0.9f, 0.01f);  // on the diagonal (9) only
  REQUIRE(gone.size() == 1);
  CHECK(gone[0] == 9);
  gone = b.erase(0.4f, 0.5f, 0.01f);  // on the chain's second line (8)
  REQUIRE(gone.size() == 1);
  CHECK(gone[0] == 8);
  CHECK(b.shapes().empty());

  // fading: alive, fading, gone
  Shape s;
  s.style.life_ms = 100, s.style.fade_ms = 100;
  CHECK(s.alpha_at(50) == 1.f);
  CHECK(s.alpha_at(150) == Catch::Approx(0.5f));
  CHECK(s.alpha_at(250) < 0);

  // malformed and unknown ops are dropped whole
  CHECK_FALSE(decode(std::string("\x01\x02", 2), ops));
  CHECK_FALSE(decode(std::string("\x01\x63", 2), ops));
  // a payload ending before the delays still decodes (delays default to 0)
  CHECK(decode(std::string("\x01\x00", 2), ops));
  CHECK(ops.size() == 1);
}
