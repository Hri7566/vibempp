#include "app/app.h"

#include <sys/resource.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <simdjson.h>
#include <array>
#include <clocale>
#include <ctime>
#include <tuple>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <random>
#include <set>
#include <sstream>

#include "app/chat_format.h"
#include "app/drawboard.h"
#include "app/line_edit.h"
#include "app/oauth_local.h"

namespace {
#ifdef __EMSCRIPTEN__
constexpr bool kWeb = true;  // the browser build (WebAssembly)
void (*g_web_font_ready)(const char* path) = nullptr;  // set by the running app
void (*g_web_paste)(const char* text) = nullptr;       // set by the running app
// SDL 3.4 has no browser clipboard: copies also go to the system clipboard here,
// and pastes arrive from the page's paste event (shell.html) via vibempp_paste.
EM_JS(void, web_clipboard_write, (const char* t), {
  const s = UTF8ToString(t);
  if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(s).catch((e) => console.warn("vibempp: copy:", e.message));
});
// write /user (IndexedDB, mounted by shell.html) back to the browser's storage
EM_JS(void, web_fs_sync, (), {
  FS.syncfs(false, function(err) { if (err) console.warn("vibempp: saving files:", err); });
});
EM_JS(char*, web_user_agent, (), { return stringToNewUTF8(navigator.userAgent || ""); });
// for buttons ("Paste"): asks the browser for the clipboard (it may prompt)
EM_JS(void, web_clipboard_request, (), {
  if (!navigator.clipboard || !navigator.clipboard.readText) return;
  navigator.clipboard.readText().then((t) => Module.ccall("vibempp_paste", null, ["string"], [t])).catch(() => {});
});
#else
constexpr bool kWeb = false;
#endif
// Copies text to the clipboard (the system one, in the browser build too).
void set_clipboard(const std::string& t) {
  SDL_SetClipboardText(t.c_str());
#ifdef __EMSCRIPTEN__
  web_clipboard_write(t.c_str());
#endif
}
}  // namespace
#include "proto/notes.h"
#include "util/clock.h"

namespace mpp {

namespace {

constexpr uint32_t kOwnSrc = 1;

// Blends c toward white until its luminance is at least `min_lum`, keeping the hue.
Rgba readable_on_dark(Rgba c, float min_lum = 0.45f) {
  const float l = luminance(c);
  if (l >= min_lum) return c;
  const float t = (min_lum - l) / std::max(1e-3f, 1 - l);
  auto mix = [&](uint8_t v) { return uint8_t(std::lround(float(v) + (255.f - float(v)) * t)); };
  return {mix(c.r), mix(c.g), mix(c.b), c.a};
}

uint32_t src_hash(std::string_view id) {
  uint32_t h = 2166136261u;
  for (char c : id) h = (h ^ uint8_t(c)) * 16777619u;
  return h < 2 ? h + 2 : h;  // 0/1 reserved
}

SDL_FColor fc(Rgba c, float alpha_mul = 1.f) {
  return {c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f * alpha_mul};
}

Rgba mix(Rgba a, Rgba b, float t) {
  auto l = [t](uint8_t x, uint8_t y) { return uint8_t(x + (y - x) * t); };
  return {l(a.r, b.r), l(a.g, b.g), l(a.b, b.b), l(a.a, b.a)};
}

Rgba with_alpha(Rgba c, float a) {
  c.a = uint8_t(std::clamp(a, 0.f, 1.f) * 255);
  return c;
}

constexpr Rgba kWhite{255, 255, 255, 255}, kBlack{0, 0, 0, 255};

struct FRect {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

// Batched untextured geometry: all rectangles/triangles of a layer become a
// single SDL_RenderGeometry call.
struct Batch {
  std::vector<SDL_Vertex> v;
  std::vector<int> idx;
  void clear() {
    v.clear();
    idx.clear();
  }
  int vert(float x, float y, Rgba c) {
    v.push_back({{x, y}, fc(c), {0, 0}});
    return int(v.size()) - 1;
  }
  void quad4(float x, float y, float w, float h, Rgba tl, Rgba tr, Rgba br, Rgba bl) {
    int a = vert(x, y, tl), b = vert(x + w, y, tr), c = vert(x + w, y + h, br), d = vert(x, y + h, bl);
    idx.insert(idx.end(), {a, b, c, a, c, d});
  }
  void rect(float x, float y, float w, float h, Rgba c) { quad4(x, y, w, h, c, c, c, c); }
  void rect(const FRect& r, Rgba c) { rect(r.x, r.y, r.w, r.h, c); }
  void vgrad(float x, float y, float w, float h, Rgba top, Rgba bot) { quad4(x, y, w, h, top, top, bot, bot); }
  void tri(float x0, float y0, float x1, float y1, float x2, float y2, Rgba c) {
    int a = vert(x0, y0, c), b = vert(x1, y1, c), d = vert(x2, y2, c);
    idx.insert(idx.end(), {a, b, d});
  }
  void outline(const FRect& r, float t, Rgba c) {
    rect(r.x, r.y, r.w, t, c);
    rect(r.x, r.y + r.h - t, r.w, t, c);
    rect(r.x, r.y + t, t, r.h - 2 * t, c);
    rect(r.x + r.w - t, r.y + t, t, r.h - 2 * t, c);
  }
  // A rounded rect's border, t px wide, anti-aliased on both edges.
  void rring(const FRect& r, float rad, float t, Rgba c) {
    rad = std::min({rad, r.w / 2, r.h / 2});
    if (rad < 1) return outline(r, t, c);
    const int seg = std::clamp(int(rad * 0.75f), 4, 24);
    const float cx[4] = {r.x + r.w - rad, r.x + r.w - rad, r.x + rad, r.x + rad};
    const float cy[4] = {r.y + rad, r.y + r.h - rad, r.y + r.h - rad, r.y + rad};
    const float a0[4] = {-float(M_PI) / 2, 0, float(M_PI) / 2, float(M_PI)};
    // the line's middle, half its width in from the edge; clear half a pixel beyond each side
    const float mid = rad - t / 2, half = t / 2 + 0.5f;
    const float ro = mid + half, ri = std::max(0.f, mid - half);
    Rgba clear = c;
    clear.a = 0;
    const int n = 4 * (seg + 1);
    const int base = int(v.size());
    for (int k = 0; k < 4; k++)
      for (int i = 0; i <= seg; i++) {
        const float a = a0[k] + float(M_PI) / 2 * i / seg;
        const float ca = std::cos(a), sa = std::sin(a);
        vert(cx[k] + ca * ro, cy[k] + sa * ro, clear);
        vert(cx[k] + ca * mid, cy[k] + sa * mid, c);
        vert(cx[k] + ca * ri, cy[k] + sa * ri, clear);
      }
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      const int o0 = base + 3 * i, m0 = o0 + 1, i0 = o0 + 2, o1 = base + 3 * j, m1 = o1 + 1, i1 = o1 + 2;
      idx.insert(idx.end(), {o0, m0, m1, o0, m1, o1, m0, i0, i1, m0, i1, m1});
    }
  }
  // Rounded rect with an anti-aliased edge: a solid core inset by half a pixel
  // plus a one-pixel ring fading to transparent.
  void rrect(const FRect& r, float rad, Rgba c) { rrect_v(r, rad, c, c); }
  // ... with a vertical gradient (top to bottom)
  void rrect_v(const FRect& r, float rad, Rgba top, Rgba bot) {
    rad = std::min({rad, r.w / 2, r.h / 2});
    if (rad < 1) return vgrad(r.x, r.y, r.w, r.h, top, bot);
    auto at = [&](float y) {
      const float t = std::clamp((y - r.y) / std::max(1.f, r.h), 0.f, 1.f);
      auto l = [t](uint8_t a, uint8_t b) { return uint8_t(std::lround(a + (b - a) * t)); };
      return Rgba{l(top.r, bot.r), l(top.g, bot.g), l(top.b, bot.b), l(top.a, bot.a)};
    };
    const int seg = std::clamp(int(rad * 0.75f), 4, 24);
    const float cx[4] = {r.x + r.w - rad, r.x + r.w - rad, r.x + rad, r.x + rad};
    const float cy[4] = {r.y + rad, r.y + r.h - rad, r.y + r.h - rad, r.y + rad};
    const float a0[4] = {-float(M_PI) / 2, 0, float(M_PI) / 2, float(M_PI)};
    const int center = vert(r.x + r.w / 2, r.y + r.h / 2, at(r.y + r.h / 2));
    const int n = 4 * (seg + 1);
    const int base = int(v.size());
    for (int k = 0; k < 4; k++)
      for (int i = 0; i <= seg; i++) {
        const float a = a0[k] + float(M_PI) / 2 * i / seg;
        const float ca = std::cos(a), sa = std::sin(a);
        const float iy = cy[k] + sa * (rad - 0.5f), oy = cy[k] + sa * (rad + 0.5f);
        Rgba clear = at(oy);
        clear.a = 0;
        vert(cx[k] + ca * (rad - 0.5f), iy, at(iy));    // inner (solid)
        vert(cx[k] + ca * (rad + 0.5f), oy, clear);    // outer (fringe)
      }
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      const int in0 = base + 2 * i, out0 = in0 + 1, in1 = base + 2 * j, out1 = in1 + 1;
      idx.insert(idx.end(), {center, in0, in1, in0, out0, out1, in0, out1, in1});
    }
  }
  void flush(SDL_Renderer* r) {
    if (!idx.empty()) SDL_RenderGeometry(r, nullptr, v.data(), int(v.size()), idx.data(), int(idx.size()));
    clear();
  }
};

struct Blip {
  double t;
  Rgba c;
};
struct KeyVis {
  double played = -1e9;
  Rgba color;
  std::array<Blip, 6> blips{};
  uint8_t n = 0, head = 0;
  void add(double t, Rgba c) {
    blips[head] = {t, c};
    head = uint8_t((head + 1) % blips.size());
    if (n < blips.size()) n++;
    played = t;
    color = c;
  }
};
struct VisEvent {
  double t;
  Rgba c;
  uint8_t key;
  uint32_t src;  // who played it (for the name bounce)
  bool operator<(const VisEvent& o) const { return t > o.t; }
};
struct Notice {
  std::string title, text;
  double created, expires;
  std::string id;      // server notifications with the same id replace each other
  std::string target;  // CSS selector from the server ("#piano", "#room"...); empty = top of screen
  bool short_ = false; // class "short": no title
  bool midi = false;    // the "MIDI Connections" dialog (interactive body)
};

enum class Modal { None, NewRoom, RoomSettings, Settings, UserSettings, Prompt, SiteBan, Login, Antibot };

// The site's ban reasons: {value sent, label shown}. The last is "Custom...".
constexpr std::pair<const char*, const char*> kBanReasons[] = {
    {"Discrimination against others", "Discrimination"},
    {"Discussion of inappropriate topics through chat or names", "Inappropriate discussion"},
    {"Sharing or advertising inappropriate content", "Sharing inappropriate content"},
    {"Discussing self-harm or very negative topics", "Discussing self-harm"},
    {"Spamming the piano in lobbies", "Piano spam in lobbies"},
    {"Spamming chat in lobbies", "Chat spam in lobbies"},
    {"Evading site-wide punishments", "Evading site-wide punishments"},
    {"Evading user's mutes or kickbans", "Evading mutes or kickbans"},
    {"Exploiting bugs", "Exploiting bugs"},
    {"Phishing or IP grabbing", "Phishing/IP grabbing"},
    {"Abusing bots or scripts", "Abusing bots or scripts"},
    {"Promoting violence or illegal activities", "Promoting violence/illegal activities"},
    {"Promoting breaking the rules", "Promoting breaking the rules"},
    {"Giving out another user's personal information without their consent", "Giving other user's personal information"},
    {"Sending similar messages throughout multiple rooms", "Sending the same message in many rooms"},
    {"Spamming the piano throughout multiple rooms to annoy users", "Spamming the piano in many rooms"},
    {"Holding the crown in a room that does not belong to you", "Holding the crown in someone else's room"},
    {"Abusing permissions or higher quotas", "Abusing permissions/quotas"},
    {"Misleading others through impersonation", "Impersonation"},
    {"Lying about users on the site in a way that negatively affects them", "Lying about other users"},
    {"custom", "Custom..."},
};
constexpr int kBanCustom = int(std::size(kBanReasons)) - 1;
constexpr const char* kBanUnits[] = {"sec", "min", "hours", "days", "weeks", "months", "years", "perm"};
constexpr int64_t kBanUnitMs[] = {1000, 60000, 3600000, 86400000, 604800000, 2592000000LL, 31536000000LL, -1};
constexpr int kBanPermanent = 7;

// MPP keyboard layout (US positions via scancodes): note, octave offset.
struct Binding {
  SDL_Scancode sc;
  const char* note;
  int oct;
};
constexpr Binding kLayout[] = {
    {SDL_SCANCODE_A, "gs", 0},          {SDL_SCANCODE_Z, "a", 0},           {SDL_SCANCODE_S, "as", 0},
    {SDL_SCANCODE_X, "b", 0},           {SDL_SCANCODE_C, "c", 1},           {SDL_SCANCODE_F, "cs", 1},
    {SDL_SCANCODE_V, "d", 1},           {SDL_SCANCODE_G, "ds", 1},          {SDL_SCANCODE_B, "e", 1},
    {SDL_SCANCODE_N, "f", 1},           {SDL_SCANCODE_J, "fs", 1},          {SDL_SCANCODE_M, "g", 1},
    {SDL_SCANCODE_K, "gs", 1},          {SDL_SCANCODE_COMMA, "a", 1},       {SDL_SCANCODE_L, "as", 1},
    {SDL_SCANCODE_PERIOD, "b", 1},      {SDL_SCANCODE_SLASH, "c", 2},       {SDL_SCANCODE_APOSTROPHE, "cs", 2},
    {SDL_SCANCODE_1, "gs", 1},          {SDL_SCANCODE_Q, "a", 1},           {SDL_SCANCODE_2, "as", 1},
    {SDL_SCANCODE_W, "b", 1},           {SDL_SCANCODE_E, "c", 2},           {SDL_SCANCODE_4, "cs", 2},
    {SDL_SCANCODE_R, "d", 2},           {SDL_SCANCODE_5, "ds", 2},          {SDL_SCANCODE_T, "e", 2},
    {SDL_SCANCODE_Y, "f", 2},           {SDL_SCANCODE_7, "fs", 2},          {SDL_SCANCODE_U, "g", 2},
    {SDL_SCANCODE_8, "gs", 2},          {SDL_SCANCODE_I, "a", 2},           {SDL_SCANCODE_9, "as", 2},
    {SDL_SCANCODE_O, "b", 2},           {SDL_SCANCODE_P, "c", 3},           {SDL_SCANCODE_MINUS, "cs", 3},
    {SDL_SCANCODE_LEFTBRACKET, "d", 3}, {SDL_SCANCODE_EQUALS, "ds", 3},     {SDL_SCANCODE_RIGHTBRACKET, "e", 3},
};

int semitone(std::string_view n) {
  static constexpr std::pair<std::string_view, int> t[] = {{"c", 0},  {"cs", 1}, {"d", 2},  {"ds", 3},
                                                           {"e", 4},  {"f", 5},  {"fs", 6}, {"g", 7},
                                                           {"gs", 8}, {"a", 9},  {"as", 10}, {"b", 11}};
  for (auto [k, v] : t)
    if (k == n) return v;
  return 0;
}

double percentile(std::vector<float> v, double p) {
  if (v.empty()) return 0;
  size_t k = size_t(std::clamp(p, 0.0, 1.0) * double(v.size() - 1));
  std::nth_element(v.begin(), v.begin() + long(k), v.end());
  return v[k];
}

long proc_status_kb(const char* key) {
  std::ifstream f("/proc/self/status");
  std::string line;
  const size_t n = std::strlen(key);
  while (std::getline(f, line))
    if (line.compare(0, n, key) == 0) return std::strtol(line.c_str() + n, nullptr, 10);
  return 0;
}

}  // namespace

// =============================================================================

struct App::Impl {
  App* self = nullptr;
  AppOptions opt;
  Config cfg;
  SDL_Window* win = nullptr;
  SDL_Renderer* ren = nullptr;
  Text text;
  AudioOut audio;
  MidiIn midi;
  // Discord login: a local redirect listener and the browser
  OAuthLocal oauth;
  bool discord_waiting = false;
  double discord_started = 0;
  std::string discord_status;
  MppClient client;
  bool running = true;
  float s = 1;  // UI scale
  int W = 0, H = 0;

  // visuals
  std::array<KeyVis, kNumKeys> keys{};
  std::priority_queue<VisEvent> vis;
  std::vector<Notice> notices;
  Batch batch;

  // input
  struct Input {
    float mx = -1, my = -1;
    bool pressed = false, released = false, held = false, consumed = false;
    bool rpressed = false;  // right button went down this frame
    float wheel = 0;
  } in;
  enum Layer { Base = 0, Popup = 1, ModalL = 2 };
  int top_layer = 0;
  std::array<int, SDL_SCANCODE_COUNT> held_keys;  // scancode -> key index
  bool caps_held = false;
  int transpose = 0;
  int mouse_key = -1;  // piano key held by the mouse
  float local_vel_y = 0.5f;

  // UI state
  Modal modal = Modal::None;
  bool room_list_open = false;
  float room_k = 0;  // room list open/collapse animation: 0 closed .. 1 open
  std::string menu_participant;  // participant popup
  FRect menu_anchor;
  std::string* focus = nullptr;  // text field with keyboard focus
  LineEdit edit;                 // caret/selection of the focused field
  float edit_scroll = 0;         // horizontal scroll of the focused field
  std::string* drag_field = nullptr;  // field being mouse-selected
  std::string chat_input, dm_target, dm_target_name;
  struct ReplyTarget {
    std::string id, name, user_id;
    bool dm = false;
    Rgba color;
  } reply;                                          // message being replied to (id empty = none)
  std::string jump_to;                              // scroll chat to this message id
  uint64_t flash_seq = 0;                           // briefly highlighted line (after a jump)
  double flash_t = 0;
  std::set<std::pair<uint64_t, int>> spoilers_open;  // (chat line seq, spoiler index) clicked open
  std::unordered_map<uint64_t, std::vector<chatfmt::Span>> fmt_cache;  // parsed chat lines by seq
  // ---- theme: dark or light UI, plus one accent color ----
  Rgba ui_accent{0x4a, 0x90, 0xd9, 255};
  std::string f_ui_color;
  // Light mode flips neutral greys (panels, text, borders); colors stay.
  Rgba ui(Rgba c) const {
    if (!prefs.light_theme) return c;
    const int mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b});
    if (mx - mn > 10) return c;
    return {uint8_t(255 - c.r), uint8_t(255 - c.g), uint8_t(255 - c.b), c.a};
  }
  Rgba acc(uint8_t a = 255) const { return {ui_accent.r, ui_accent.g, ui_accent.b, a}; }
  // the accent blended into the panel color (row highlights)
  Rgba acc_dim(float t) const {
    const Rgba base = prefs.light_theme ? Rgba{0xf2, 0xf2, 0xf4, 255} : Rgba{0x1c, 0x1c, 0x1c, 255};
    return mix(base, ui_accent, t);
  }
  // a lighter accent, for text on dark panels (darker on light ones)
  Rgba acc_text() const { return prefs.light_theme ? mix(ui_accent, kBlack, 0.25f) : mix(ui_accent, kWhite, 0.3f); }
  float unmuted_volume = 0.8f;  // restored when unmuting
  Rgba chat_shadow{0x88, 0x88, 0x88, 255};
  // Like the site, every chat line gets the same shadow (#888, #aaa while
  // chatting); kept partly transparent so bright text doesn't look doubled.
  Rgba chat_shadow_for(Rgba) const {
    const uint8_t a = uint8_t(130 * text_shadow_k());
    if (prefs.text_shadow == 2) return {0, 0, 0, 160};
    return focus == &chat_input ? Rgba{0xaa, 0xaa, 0xaa, a} : Rgba{0x88, 0x88, 0x88, a};
  }
  double focus_t = -1e9;  // when the focused field got focus (outline fade)  // chat text-shadow color (set per frame)
  // generic prompt / confirm dialog (like the site's prompt() and confirm())
  std::string prompt_title, prompt_text, f_prompt;
  bool prompt_field = false;
  std::function<void(const std::string&)> prompt_ok;
  // site ban dialog
  std::string f_ban_id, f_ban_reason, f_ban_dur, f_ban_note, ban_error;
  int ban_reason = 0, ban_unit = 2;
  bool ban_list_open = false;
  FRect ban_list_rect{}, ban_select_rect{};
  std::string id_copied;         // participant menu: id just copied (feedback)
  double id_copied_t = -1e9;
  // note quota bar (like the site: drops instantly, refills over 2 s)
  float quota_shown = 1, quota_from = 1, quota_to = 1;
  double quota_anim_t = 0;
  int vol_drag = 0;              // which volume control is being dragged (0 = none)
  bool title_alert = false;                          // window title shows a mention/reply alert
  std::string title_alert_text, title_shown;         // the alert's text; what the title is now
  bool want_hand = false;                            // pointer cursor this frame (hovering a link)
  SDL_Cursor* cursor_hand = nullptr;
  SDL_Cursor* cursor_arrow = nullptr;
  bool cursor_is_hand = false;
  SDL_Cursor* cursor_resize = nullptr;
  bool want_resize = false, cursor_is_resize = false;
  // Smoothly animated scroll offset: input moves target, pos eases toward it.
  struct Smooth {
    float target = 0, pos = 0;
    void step(float dt) {
      pos += (target - pos) * (1 - std::exp(-dt * 16));
      if (std::fabs(target - pos) < 0.3f) pos = target;
    }
    void reset() { target = pos = 0; }
  };
  Smooth chat_sc, room_sc, sound_sc;
  Smooth chat_open_anim;  // 0..100: the open-chat panel sliding up
  float room_chat_k = 1;  // 1: the room allows chat, 0: hidden (fades between)
  SDL_Texture* chat_fade_tex = nullptr;  // chat drawn here while it fades
  int chat_fade_w = 0, chat_fade_h = 0;
  // Images from the official site's client/ folder, loaded at run time (the
  // site is GPL-3.0, so they are not copied into this repo). Missing ones fall
  // back to drawn shapes.
  struct SiteImg {
    SDL_Texture* t = nullptr;
    float w = 0, h = 0;
    explicit operator bool() const { return t != nullptr; }
  };
  SiteImg img_crown, img_cursor, img_arrow, img_volume, img_nochat, img_crownsolo;
  std::string site_dir;
  // mpp-icons (button icons; shown with "Show button icons"), by file name without .png
  std::map<std::string, SiteImg> icons;
  // MPP hats (github.com/Hri7566/hats): names from hats.yml, images from assets/
  std::string hats_dir;
  std::vector<std::pair<std::string, std::string>> hat_list;  // id, name, in hats.yml order
  mutable std::map<std::string, SiteImg> hat_tex;            // loaded on first use (misses cached too)
  std::map<std::string, std::string> part_hats;              // participant id -> hat id
  std::map<std::string, double> hat_queried;                 // participant id -> when we asked
  std::string my_hat;
  std::string hat_hovered;  // the Hats tab: the tile under the mouse last frame (previewed)
  double hat_budget = 10, hat_budget_t = 0;
  // Drawings: the "Multiplayer Piano Optimizations [Drawing]" userscript's
  // shapes (Settings → Misc, off by default). Shift+drag draws, Ctrl+drag erases.
  drawboard::Board board;
  drawboard::Encoder draw_out;
  struct PendingDrawOp {
    double at;
    drawboard::Op op;
    std::string owner;
    bool bot;
  };
  std::vector<PendingDrawOp> draw_pending;  // received ops waiting for their delay
  std::set<std::string> drawing_mutes;      // user ids whose drawings are hidden
  bool draw_active = false, draw_chain_started = false;
  float draw_lx = 0, draw_ly = 0;  // last point (0..1)
  double draw_move_t = 0, draw_flush_t = 0;
  struct DrawText {
    SDL_Texture* tex = nullptr;
    int w = 0, h = 0;
    float px = 0;  // the font size it was rendered at
  };
  std::unordered_map<uint32_t, DrawText> draw_text_cache;
  // Client settings (the site's Client Settings, plus a few of our own).
  struct Prefs {
    bool chat_timestamps = false, chat_ids = false, chat_no_colors = false, chat_hide = false;
    bool chat_text_color = true;  // message text in the name color
    bool unspoiler = false;       // spoilers as red text instead of a cover box
    bool button_icons = false;    // mpp-icons in the bottom bar buttons
    bool cancel_dms = false, flash_mention = true;
    bool piano_notes = false, piano_hide = false;
    bool midi_no_drums = true;
    bool dark_bg = false, hide_cursors = false, hide_bots = false, own_cursor = false, snowflakes = false;
    bool smooth_cursors = true, reduce_motion = false, vsync = true;
    int fps_cap = 0;  // 0 = unlimited
    int text_shadow = 0;  // 0 site, 1 soft, 2 dark, 3 off
    bool light_theme = false;
    bool midi_out_own = true;  // site default: "Output own notes to MIDI"
    bool rejoin_room = false;  // launch into the last room instead of the lobby
    bool cursor_shift_only = false;  // send cursor moves only while Shift is held
    bool fullscreen = false;         // desktop only (F11); the browser has its own
    bool drawings = false;           // the drawing userscript's shapes (off unless turned on)
    float ui_scale = 1.f;            // times the display's own scale (Settings → Appearance)
  } prefs;
  static constexpr float kUiScaleMin = 0.6f, kUiScaleMax = 2.f;
  int slider_drag = -1;  // which settings slider is being dragged
  // S() = the display's scale (HiDPI) times the user's UI scale
  float wanted_scale() const { return std::max(1.f, SDL_GetWindowDisplayScale(win)) * prefs.ui_scale; }
  void apply_scale() {
    if (!win) return;
    const float ns = wanted_scale();
    if (ns == s) return;
    s = ns;
    text.set_scale(s);
  }
  std::vector<std::pair<const char*, bool*>> pref_bools() {
    return {{"chat_timestamps", &prefs.chat_timestamps}, {"chat_ids", &prefs.chat_ids},
            {"chat_no_colors", &prefs.chat_no_colors},   {"chat_text_color", &prefs.chat_text_color},   {"unspoiler", &prefs.unspoiler}, {"button_icons", &prefs.button_icons},   {"chat_hide", &prefs.chat_hide},
            {"cancel_dms", &prefs.cancel_dms},           {"flash_mention", &prefs.flash_mention},
            {"piano_notes", &prefs.piano_notes},         {"piano_hide", &prefs.piano_hide},
            {"midi_no_drums", &prefs.midi_no_drums},     {"dark_bg", &prefs.dark_bg},
            {"hide_cursors", &prefs.hide_cursors},       {"hide_bots", &prefs.hide_bots},
            {"own_cursor", &prefs.own_cursor},           {"snowflakes", &prefs.snowflakes},
            {"smooth_cursors", &prefs.smooth_cursors},   {"reduce_motion", &prefs.reduce_motion},
            {"vsync", &prefs.vsync},                     {"light_theme", &prefs.light_theme},
            {"midi_out_own", &prefs.midi_out_own},
            {"rejoin_room", &prefs.rejoin_room},
            {"cursor_shift_only", &prefs.cursor_shift_only}, {"drawings", &prefs.drawings},
            {"fullscreen", &prefs.fullscreen}};
  }
  void load_prefs() {
    // like the site, snowflakes default on in December
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
    localtime_r(&tt, &tm);
    prefs.snowflakes = tm.tm_mon == 11;
    prefs.vsync = opt.vsync;
    for (auto& [k, v] : pref_bools()) {
      const std::string c = cfg.get(std::string("pref_") + k);
      if (c == "1") *v = true;
      else if (c == "0") *v = false;
    }
    if (!opt.vsync) prefs.vsync = false;  // --no-vsync wins
    prefs.fps_cap = std::clamp(std::atoi(cfg.get("pref_fps_cap", "0").c_str()), 0, 1000);
    prefs.text_shadow = std::clamp(std::atoi(cfg.get("pref_text_shadow", "0").c_str()), 0, 3);
    prefs.ui_scale = std::clamp(cfg.get_float("pref_ui_scale", 1.f), kUiScaleMin, kUiScaleMax);
    if (text.ready()) apply_scale();  // fonts made before the prefs were read
    if (Rgba c; parse_hex_color(cfg.get("pref_ui_color"), c)) ui_accent = c;
    apply_prefs();
  }
  void save_prefs() {
    for (auto& [k, v] : pref_bools()) cfg.set(std::string("pref_") + k, *v ? "1" : "0");
    cfg.set("pref_fps_cap", std::to_string(prefs.fps_cap));
    cfg.set("pref_text_shadow", std::to_string(prefs.text_shadow));
    {
      char b[16];
      std::snprintf(b, sizeof b, "%.2f", prefs.ui_scale);
      cfg.set("pref_ui_scale", b);
    }
    cfg.set("pref_ui_color", to_hex(ui_accent));
  }
  // Settings → Appearance → Text shadow: the UI's (#444 like the site) and chat's (#888 / #aaa)
  float text_shadow_k() const {
    static constexpr float k[] = {1.f, 0.45f, 1.f, 0.f};
    return k[std::clamp(prefs.text_shadow, 0, 3)];
  }
  void apply_text_shadow() {
    text.shadow_k = text_shadow_k();
    text.shadow_rgb = prefs.text_shadow == 2 ? Rgba{0, 0, 0, 255} : Rgba{0x44, 0x44, 0x44, 255};
  }
  void apply_prefs() {
    apply_text_shadow();
    if (ren) SDL_SetRenderVSync(ren, prefs.vsync ? 1 : 0);
    // borderless fullscreen on the window's display (SDL's default "desktop" mode)
    if (win && !kWeb && bool(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != prefs.fullscreen)
      SDL_SetWindowFullscreen(win, prefs.fullscreen);
    client.set_smooth_cursors(prefs.smooth_cursors);
    midi.set_ignore_drums(prefs.midi_no_drums);
    show_own_cursor = prefs.own_cursor;
  }
  static bool is_bot(const Participant& p) {
    if (!p.has_tag || p.tag_text.size() != 3) return false;
    return (p.tag_text[0] | 32) == 'b' && (p.tag_text[1] | 32) == 'o' && (p.tag_text[2] | 32) == 't';
  }
  // settings dialog state
  int settings_tab = 0, settings_prev_tab = 0;
  double settings_tab_t = -1e9;
  Smooth tab_ind_x, tab_ind_w, settings_sc;
  std::map<const void*, float> switch_anim;  // toggle knob positions
  // spoiler reveal animation: (line seq, spoiler) -> 0 hidden .. 1 shown
  std::map<std::pair<uint64_t, int>, float> spoiler_anim;
  // snowflakes
  struct Flake {
    float x, y;
    float z;       // depth 0 (far) .. 1 (near): scales size, opacity and speed
    float wob;     // wobble angle
    float wob_sp;  // wobble speed (rad/s)
    float drift;   // slight sideways drift (px/s at scale 1)
  };
  std::vector<Flake> flakes;
  // chat docked as a left sidebar; the rest of the view is drawn beside it
  bool chat_sidebar = false;
  Smooth sidebar_anim;  // animated sidebar width (px)
  static constexpr float kSidebarDefault = 0.18f;
  float sidebar_frac = kSidebarDefault;  // sidebar width as a fraction of the window (drag its edge)
  bool sidebar_drag = false;
  double sidebar_edge_click_t = -1e9;  // double-click the edge: back to the default width
  int full_W = 0;       // window width; W is the main view's width
  float view_off = 0;   // main view's left edge in the window
  float raw_mx = 0;     // mouse x in window coordinates
  // room back/forward history
  std::vector<std::string> room_hist;
  int room_hist_i = -1;
  bool room_nav = false;
  std::string last_room;
  float anim_dt = 0;  // seconds since last frame (clamped); 1 with reduced motion
  float real_dt = 0;  // seconds since last frame (clamped), always
  double now_ms = 0, last_frame_ms = 0;
  // open animations: time each popup appeared
  double room_open_t = 0, sound_open_t = 0, menu_open_t = 0, modal_open_t = 0;
  // Modals are drawn into a texture and composited with an opacity, so they
  // fade in, and the last frame keeps fading out after the modal closes.
  SDL_Texture* modal_tex = nullptr;
  SDL_Texture* piano_tex = nullptr;  // "spin" rooms: the piano is drawn here, then rotated
  int piano_tex_w = 0, piano_tex_h = 0;
  int modal_tex_w = 0, modal_tex_h = 0;
  bool modal_tex_ok = false;
  double modal_close_t = -1e9;
  float modal_alpha = 0;
  static constexpr double kModalFadeIn = 180, kModalFadeOut = 160;
  bool prev_room_open = false, prev_sound_open = false;
  std::string prev_menu;
  Modal prev_modal = Modal::None;
  std::unordered_map<uint32_t, double> bounce_at;  // src -> last note start (name bounce)
  // sound selector
  bool sound_list_open = false;
  // bottom-bar overflow: buttons that don't fit (and the volume, when even it
  // doesn't) go in a "⋯" menu, so everything stays reachable on small windows
  struct BarItem {
    std::string label;
    bool enabled = true, active = false;
    const char* id = nullptr;
    std::function<void(float)> act;  // gets the x it was clicked at
  };
  std::vector<BarItem> more_items;
  bool more_open = false, more_has_volume = false;
  FRect more_rect;
  double more_open_t = 0;
  float sound_anchor_x = 0;
  std::vector<std::string> sf_files;
  std::string f_room_name, f_name, f_color, f_color2, f_limit, f_url, f_token;
  bool f_visible = true, f_chat = true, f_crownsolo = false, f_nocuss = false;
  bool f_show_token = false, f_remember = true;
  bool remember_token = true;  // persist tokens (unchecked on the login screen: session only)
  bool show_stats = false;
  bool show_own_cursor = false;
  std::string local_color = "#777777";

  // piano geometry (computed in layout)
  float px = 0, py = 0, pw = 0, ph = 0, wkw = 0, wkh = 0, bkw = 0, bkh = 0;
  std::array<FRect, kNumKeys> key_rect{};

  // stats
  std::vector<float> frame_ms_ring = std::vector<float>(600, 0.f);
  size_t ring_pos = 0;
  std::vector<float> bench_frames, bench_update, bench_draw;
  std::vector<float> bench_intervals;  // frame start to frame start (what a browser's rAF deltas measure)
  std::chrono::steady_clock::time_point last_frame_start{};
  uint64_t frames = 0, notes_scheduled = 0, notes_visual_dropped = 0;
  double fps_t0 = 0;
  uint64_t fps_frames0 = 0, msgs0 = 0, notes0 = 0;
  double fps = 0, msgs_ps = 0, notes_ps = 0;

  // synthetic load
  std::mt19937 rng{42};
  double synth_next_note = 0, synth_next_move = 0;
  double synth_note_acc = 0;

  // ------------------------------------------------------------------ helpers
  float S(float v) const { return v * s; }
  // Narrows the clip to r (within any clip already set) and restores the
  // previous clip when it goes out of scope, so widgets inside scrolled,
  // clipped panels don't undo the panel's clip.
  struct ClipScope {
    SDL_Renderer* ren;
    SDL_Rect prev{};
    bool had = false;
    ClipScope(SDL_Renderer* r, SDL_Rect c) : ren(r) {
      had = SDL_RenderClipEnabled(ren) && SDL_GetRenderClipRect(ren, &prev);
      if (had) {
        SDL_Rect both;
        if (!SDL_GetRectIntersection(&prev, &c, &both)) both = {c.x, c.y, 0, 0};
        c = both;
      }
      SDL_SetRenderClipRect(ren, &c);
    }
    ~ClipScope() { SDL_SetRenderClipRect(ren, had ? &prev : nullptr); }
  };

  // 0..1 ease-out progress of an animation that started at t0 (ms).
  float appear(double t0, double dur_ms = 140) const {
    if (prefs.reduce_motion) return 1;
    const float t = float(std::clamp((now_ms - t0) / dur_ms, 0.0, 1.0));
    return 1 - (1 - t) * (1 - t) * (1 - t);
  }

  bool hit(const FRect& r, int layer) {
    return layer >= top_layer && !in.consumed && r.contains(in.mx, in.my);
  }
  bool clicked(const FRect& r, int layer) {
    if (in.pressed && hit(r, layer)) {
      in.consumed = true;
      return true;
    }
    return false;
  }

  // target colors of the current room
  // Like the site: the room's color and color2; without color2, color minus
  // 0x40 per channel; without a color (or with "Force dark background"), the
  // site's defaults #220022 / #000022.
  bool room_has_color() const {
    Rgba c;
    return client.online() && !prefs.dark_bg && parse_hex_color(client.channel().settings.color, c);
  }
  Rgba room_color_target() const {
    if (!client.online() && !prefs.dark_bg) return {0x3b, 0x50, 0x54, 255};  // offline: our own
    if (!room_has_color()) return {0x22, 0x00, 0x22, 255};
    return hex_or(client.channel().settings.color, {0x22, 0x00, 0x22, 255});
  }
  Rgba room_color2_target() const {
    const Rgba c1 = room_color_target();
    auto minus40 = [](Rgba c) {
      auto d = [](uint8_t v) { return uint8_t(std::max(0, int(v) - 0x40)); };
      return Rgba{d(c.r), d(c.g), d(c.b), 255};
    };
    if (!client.online() && !prefs.dark_bg) return minus40(c1);
    if (!room_has_color()) return {0x00, 0x00, 0x22, 255};
    Rgba c2;
    if (parse_hex_color(client.channel().settings.color2, c2)) return c2;
    return minus40(c1);
  }
  // displayed colors: fade to a new room's colors with ease-in-out
  struct ColorFade {
    Rgba from{}, to{}, cur{};
    double t0 = -1e9;
    bool init = false;
    static constexpr double kMs = 800;
    void update(Rgba target, double now, bool instant = false) {
      if (!init || instant) {
        from = to = cur = target;
        init = true;
        return;
      }
      if (target.r != to.r || target.g != to.g || target.b != to.b) {
        from = cur;
        to = target;
        t0 = now;
      }
      float t = float(std::clamp((now - t0) / kMs, 0.0, 1.0));
      t = t < 0.5f ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3.f) / 2;  // ease-in-out (cubic)
      auto l = [t](uint8_t a, uint8_t b) { return uint8_t(std::lround(a + (b - a) * t)); };
      cur = {l(from.r, to.r), l(from.g, to.g), l(from.b, to.b), 255};
    }
  };
  ColorFade bg_fade1, bg_fade2;
  Rgba room_color() const { return bg_fade1.init ? bg_fade1.cur : room_color_target(); }
  Rgba room_color2() const { return bg_fade2.init ? bg_fade2.cur : room_color2_target(); }

  // ---- hover fades: each widget eases toward its hover state ----
  struct HoverAnim {
    float k = 0;
    uint64_t seen = 0;
  };
  std::unordered_map<uint64_t, HoverAnim> hover_anims;
  float hover_k(uint64_t key, bool hov) {
    auto& h = hover_anims[key];
    if (h.seen + 2 < frames) h.k = 0;  // wasn't drawn lately: start fresh
    h.seen = frames;
    const float tgt = hov ? 1.f : 0.f;
    if (prefs.reduce_motion) h.k = tgt;
    else h.k += (tgt - h.k) * (1 - std::exp(-anim_dt * (hov ? 22.f : 10.f)));  // quick in, gentle out
    if (std::fabs(h.k - tgt) < 0.004f) h.k = tgt;
    return h.k;
  }
  float hover_k(const FRect& r, bool hov, uint64_t salt = 0) {
    uint64_t key = salt * 0x9E3779B97F4A7C15ull;
    for (float f : {r.x, r.y, r.w, r.h}) key = (key ^ uint64_t(int64_t(std::lround(f)) & 0xffff)) * 1099511628211ull;
    return hover_k(key, hov);
  }
  void prune_hover_anims() {
    if (frames % 120) return;
    std::erase_if(hover_anims, [&](const auto& kv) { return kv.second.seen + 60 < frames; });
  }
  // a hover highlight that fades in from transparent
  static Rgba fade_in(Rgba c, float k) {
    c.a = uint8_t(c.a * k);
    return c;
  }

  // ------------------------------------------------------------------ widgets
  // icon: an mpp-icon drawn left of the label (the width must already include it, button_w)
  float button_w(std::string_view label, const SiteImg* ic = nullptr) {
    return text.measure(Font::Normal, label).w + S(20) + (ic ? S(16) + S(5) : 0);
  }
  bool button(const FRect& r, std::string_view label, int layer, bool enabled = true, bool active = false,
              const SiteImg* ic = nullptr) {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    const bool hov = enabled && hit(r, layer);
    const float hk = hover_k(r, hov, 1);
    Rgba bg = active ? mix(acc(230), mix(acc(230), kWhite, 0.15f), hk)
                     : mix(ui(Rgba{0x22, 0x22, 0x22, 200}), ui(Rgba{0x50, 0x50, 0x50, 230}), hk);
    if (!enabled) bg = ui(Rgba{0x22, 0x22, 0x22, 110});
    batch.rrect(r, S(3), bg);
    batch.flush(ren);
    auto sz = text.measure(Font::Normal, label);
    const float iw = ic ? S(16) + S(5) : 0;
    const float cx = r.x + (r.w - sz.w - iw) / 2;
    if (ic) blit(*ic, std::round(cx), std::round(r.y + (r.h - S(16)) / 2), 1, enabled ? 1.f : 0.45f);
    text.draw(Font::Normal, label, cx + iw, r.y + (r.h - sz.h) / 2,
              enabled ? ui(kWhite) : ui(Rgba{0x88, 0x88, 0x88, 255}));
    return enabled && clicked(r, layer);
  }

  bool checkbox(float x, float y, std::string_view label, bool& v, int layer) {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    FRect box{x, y, S(14), S(14)};
    auto sz = text.measure(Font::Normal, label);
    FRect all{x, y, box.w + S(6) + sz.w, std::max(box.h, sz.h)};
    // dark, high-contrast box with a check mark (modals are dark now)
    const bool h = hit(all, layer);
    batch.rrect(box, S(3), v ? acc() : mix(ui(Rgba{0x2e, 0x2e, 0x2e, 255}), ui(Rgba{0x4a, 0x4a, 0x4a, 255}), hover_k(all, h, 2)));
    batch.rring(box, S(3), std::max(1.f, S(1)), v ? acc_text() : ui(Rgba{0xaa, 0xaa, 0xaa, 255}));
    if (v) {
      const float t = std::max(1.5f, S(2));
      line(box.x + S(3), box.y + S(7.5f), box.x + S(6), box.y + S(10.5f), t, ui(kWhite));
      line(box.x + S(6), box.y + S(10.5f), box.x + S(11.5f), box.y + S(3.5f), t, ui(kWhite));
    }
    batch.flush(ren);
    text.draw(Font::Normal, label, x + box.w + S(6), y + (box.h - sz.h) / 2, ui(Rgba{0xee, 0xee, 0xee, 255}));
    if (clicked(all, layer)) {
      v = !v;
      return true;
    }
    return false;
  }

  // Text as displayed: secret fields show one '*' per codepoint.
  static std::string field_display(std::string_view v, bool secret) {
    return secret ? std::string(utf8_count(v), '*') : std::string(v);
  }
  float prefix_w(const std::string& v, size_t n, bool secret) {
    if (n == 0) return 0;
    return text.measure(Font::Normal, field_display(std::string_view(v).substr(0, n), secret)).w;
  }
  // Byte offset of the codepoint boundary nearest to x (relative to the text start).
  size_t field_index_at(const std::string& v, float x, bool secret) {
    std::vector<size_t> b{0};
    for (size_t i = 0; i < v.size();) b.push_back(i = utf8_next(v, i));
    size_t lo = 0, hi = b.size() - 1;  // last boundary with prefix_w <= x
    while (lo < hi) {
      const size_t mid = (lo + hi + 1) / 2;
      if (prefix_w(v, b[mid], secret) <= x) lo = mid;
      else hi = mid - 1;
    }
    if (lo + 1 < b.size()) {
      const float a = prefix_w(v, b[lo], secret), c = prefix_w(v, b[lo + 1], secret);
      if (x - a > c - x) lo++;
    }
    return b[lo];
  }

  // `dark`: see-through dark box with white text (the chat input); its outline
  // fades in after focusing instead of the box switching color.
  void field(const FRect& r, std::string& v, int layer, bool secret = false, std::string_view placeholder = {},
             bool dark = false) {
    const bool focused = focus == &v;
    if (dark) {
      const float k = focused ? appear(focus_t, 250) : 0.f;
      batch.rrect(r, S(2), {0, 0, 0, 70});
      batch.rring(r, S(2), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, uint8_t(30 + 140 * k)}));
    } else {
      batch.rrect(r, S(3), focused ? ui(Rgba{0x12, 0x12, 0x14, 255}) : ui(Rgba{0x24, 0x24, 0x26, 255}));
      batch.rring(r, S(3), std::max(1.f, S(1)), focused ? acc() : ui(Rgba{0x55, 0x55, 0x55, 255}));
    }
    batch.flush(ren);
    const Rgba fg = dark ? ui(kWhite) : ui(Rgba{0xee, 0xee, 0xee, 255});
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme && !dark) light_ns.emplace(text);
    const std::string shown = field_display(v, secret);
    const float lh = text.line_height(Font::Normal);
    const float ty = r.y + (r.h - lh) / 2;
    const float visible = r.w - S(12);
    float tx = r.x + S(4);
    if (focused) {
      edit.clamp(v);
      const float cx = prefix_w(v, edit.caret, secret);
      const float total = shown.empty() ? 0 : text.measure(Font::Normal, shown).w;
      edit_scroll = std::min(edit_scroll, std::max(0.f, total - visible));
      if (cx - edit_scroll > visible) edit_scroll = cx - visible;
      if (cx < edit_scroll) edit_scroll = cx;
      tx -= edit_scroll;
    } else if (!shown.empty()) {
      const float total = text.measure(Font::Normal, shown).w;
      if (total > visible) tx -= total - visible;  // show the end, like before
    }
    std::optional<ClipScope> clip_scope;
    clip_scope.emplace(ren, SDL_Rect{int(r.x + S(4)), int(r.y), int(r.w - S(8)), int(r.h)});
    if (focused && edit.has_selection()) {
      const float x0 = prefix_w(v, edit.lo(), secret), x1 = prefix_w(v, edit.hi(), secret);
      batch.rect(tx + x0, r.y + S(3), x1 - x0, r.h - S(6), acc(dark ? 200 : 150));
      batch.flush(ren);
    }
    if (shown.empty() && !placeholder.empty() && (!focused || dark))
      text.draw(Font::Normal, placeholder, tx, ty, dark ? ui(Rgba{0xdd, 0xdd, 0xdd, 200}) : ui(Rgba{0x88, 0x88, 0x88, 255}));
    else if (!shown.empty())
      text.draw(Font::Normal, shown, tx, ty, fg);
    if (focused && !edit.has_selection() && (SDL_GetTicks() / 500) % 2 == 0) {
      const float cx = tx + prefix_w(v, edit.caret, secret);
      batch.rect(cx, r.y + S(4), std::max(1.f, S(1)), r.h - S(8), dark ? ui(kWhite) : ui(kWhite));
      batch.flush(ren);
    }
    clip_scope.reset();  // back to the caller's clip
    // mouse: click places the caret, drag selects, shift+click extends
    if (clicked(r, layer)) {
      const bool was = focus == &v;
      set_focus(&v);
      const size_t i = field_index_at(v, in.mx - (r.x + S(4)) + (was ? edit_scroll : 0), secret);
      const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
      edit.move_to(i, shift && was);
      drag_field = &v;
    } else if (drag_field == &v && focus == &v && in.held) {
      edit.move_to(field_index_at(v, in.mx - (r.x + S(4)) + edit_scroll, secret), true);
    }
    if (!in.held && drag_field == &v) drag_field = nullptr;
  }

  // the room's "chat" setting: off hides chat for everyone, like the site
  bool room_chat_on() const { return !client.online() || client.channel().settings.chat; }
  void set_focus(std::string* f) {
    if (f == &chat_input && !room_chat_on()) f = nullptr;
    if (f == focus) return;
    if (focus == &chat_input) reply = {};  // leaving the chat box drops a pending reply
    focus = f;
    focus_t = now_ms;
    edit_scroll = 0;
    if (f) edit.reset(*f);
    if (f) SDL_StartTextInput(win);
    else SDL_StopTextInput(win);
  }

  // ------------------------------------------------------------------ setup
  bool init() {
    if (!SDL_Init(SDL_INIT_VIDEO | (opt.audio ? SDL_INIT_AUDIO : 0))) {
      SDL_Log("SDL_Init: %s", SDL_GetError());
      return false;
    }
    SDL_WindowFlags wflags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef __EMSCRIPTEN__
    // the canvas follows the browser window; OpenGL up front, or SDL recreates the
    // window for its WebGL renderer, and undoing fill-document then throws in SDL 3.4
    wflags |= SDL_WINDOW_FILL_DOCUMENT | SDL_WINDOW_OPENGL;
#endif
    win = SDL_CreateWindow(kSiteTitle, opt.width, opt.height, wflags);
    if (!win) {
      SDL_Log("SDL_CreateWindow: %s", SDL_GetError());
      return false;
    }
    cursor_hand = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
    cursor_resize = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
    cursor_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    ren = SDL_CreateRenderer(win, nullptr);
    if (!ren) {
      SDL_Log("SDL_CreateRenderer: %s", SDL_GetError());
      return false;
    }
    SDL_SetRenderVSync(ren, opt.vsync ? 1 : 0);
    load_site_images();
    set_window_icon();
    load_icons();
    load_hats();
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    s = wanted_scale();
    if (!text.init(ren, opt.font, s)) {
      SDL_Log("text init failed: %s", SDL_GetError());
      return false;
    }
    held_keys.fill(-1);
    chat_sidebar = cfg.get("chat_sidebar") == "1";
    if (float f = cfg.get_float("chat_sidebar_w", kSidebarDefault); f > 0.02f && f < 0.95f) sidebar_frac = f;
    load_prefs();
    if (opt.audio && audio.open(48000, opt.audio_frames, opt.max_voices)) {
      audio.synth()->set_volume(cfg.get_float("volume", 0.8f));
      // sound: --sound, else the saved choice, else MPPClassic.sf2 if found, else built-in
      std::string snd = !opt.sound.empty() ? opt.sound : cfg.get("sound");
      int bank = 0, program = 0;
      if (opt.sound.empty() && std::sscanf(cfg.get("sound_preset").c_str(), "%d:%d", &bank, &program) != 2)
        bank = program = 0;
      if (snd.empty())
        for (auto& f : AudioOut::find_soundfonts())
          if (f.ends_with("/MPPClassic.sf2")) {
            snd = f;
            break;
          }
      if (snd.empty() || snd == "builtin") audio.select_builtin();
      else audio.select_sf2(snd, bank, program);
      if (midi.available()) {
        midi.open_all(audio.synth(), kOwnSrc, split_names(cfg.get("midi_in_off")), split_names(cfg.get("midi_out_on")));
        // like the site: list the connections once at startup (when there are any)
        if (!midi.inputs().empty() || !midi.outputs().empty()) show_midi(false);
        midi_scan_t = Clock::ms();
      }
    }
    const char* gl = "";
    if (std::strcmp(SDL_GetRendererName(ren), "opengl") == 0) {
      using GetString = const unsigned char* (*)(unsigned);
      if (auto fn = reinterpret_cast<GetString>(SDL_GL_GetProcAddress("glGetString")))
        if (const unsigned char* r = fn(0x1F01 /* GL_RENDERER */)) gl = reinterpret_cast<const char*>(r);
    }
    SDL_Log("vibempp renderer: %s %s", SDL_GetRendererName(ren), gl);
    return true;
  }

  // ------------------------------------------------------------------ layout
  void layout() {
    SDL_GetRenderOutputSize(ren, &full_W, &H);
    sidebar_anim.target = chat_sidebar ? sidebar_width(float(full_W) * sidebar_frac) : 0.f;
    if (sidebar_drag) sidebar_anim.pos = sidebar_anim.target;  // follow the mouse exactly
    sidebar_anim.step(anim_dt);
    view_off = std::floor(sidebar_anim.pos);
    W = std::max(1, full_W - int(view_off));
    const float margin = S(10);
    pw = std::max(float(W) - 2 * margin, 52.f * 2);
    pw = std::floor(pw / 52) * 52;
    ph = std::floor(pw * 0.2f);
    const float maxh = float(H) * 0.45f;
    if (ph > maxh) {
      ph = maxh;
      pw = std::floor(ph / 0.2f / 52) * 52;
    }
    px = std::floor((float(W) - pw) / 2);
    py = std::floor(float(H) / 2 - ph / 2 - S(20));
    wkw = pw / 52;
    wkh = std::floor(ph * 0.9f);
    bkw = std::floor(wkw * 0.75f);
    bkh = std::floor(ph * 0.5f);
    int white = 0;
    for (int k = 0; k < kNumKeys; k++) {
      if (!is_black_key(k)) {
        key_rect[k] = {px + white * wkw, py, wkw, wkh};
        white++;
      } else {
        key_rect[k] = {px + white * wkw - bkw / 2, py, bkw, bkh};
      }
    }
  }

  int piano_hit(float x, float y, float* vel) const {
    for (int pass = 0; pass < 2; pass++)  // black keys sit on top
      for (int k = 0; k < kNumKeys; k++) {
        if (is_black_key(k) != (pass == 0)) continue;
        const FRect& r = key_rect[k];
        if (r.contains(x, y)) {
          if (vel) *vel = std::clamp(0.25f + 0.75f * (y - r.y) / r.h, 0.05f, 1.f);
          return k;
        }
      }
    return -1;
  }

  // ------------------------------------------------------------------ events
  // Editing keys for the focused field. Returns true if the key was used.
  bool edit_key(const SDL_KeyboardEvent& k) {
    std::string& v = *focus;
    edit.clamp(v);
    const bool ctrl = (k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    const bool shift = (k.mod & SDL_KMOD_SHIFT) != 0;
    const bool secret = (focus == &f_token && !f_show_token);
    auto copy = [&] {
      if (edit.has_selection() && !secret) set_clipboard(edit.selected(v));
    };
    switch (k.key) {
      case SDLK_BACKSPACE: edit.backspace(v, ctrl); return true;
      case SDLK_DELETE:
        if (shift && !ctrl) {  // Shift+Del = cut
          copy();
          if (!secret) edit.erase_selection(v);
        } else {
          edit.del(v, ctrl);
        }
        return true;
      case SDLK_LEFT: edit.left(v, ctrl, shift); return true;
      case SDLK_RIGHT: edit.right(v, ctrl, shift); return true;
      case SDLK_HOME:
      case SDLK_UP: edit.move_to(0, shift); return true;
      case SDLK_END:
      case SDLK_DOWN: edit.move_to(v.size(), shift); return true;
      case SDLK_INSERT:
        if (shift) {
          if (char* clip = SDL_GetClipboardText()) {
            edit.insert(v, clip);
            SDL_free(clip);
          }
        } else if (ctrl) {
          copy();
        }
        return true;
      default: break;
    }
    if (!ctrl) return false;
    switch (k.key) {
      case SDLK_A: edit.select_all(v); return true;
      case SDLK_C: copy(); return true;
      case SDLK_X:
        copy();
        if (!secret) edit.erase_selection(v);
        return true;
      case SDLK_V:
        if (char* clip = SDL_GetClipboardText()) {
          edit.insert(v, clip);
          SDL_free(clip);
        }
        return true;
      case SDLK_W: edit.backspace(v, true); return true;  // readline-style
      case SDLK_U:
        edit.anchor = 0;
        edit.erase_selection(v);
        return true;
      default: return true;  // swallow other Ctrl combos so they don't type or play
    }
  }

  void key_event(const SDL_KeyboardEvent& k, bool down) {
    if (k.scancode == SDL_SCANCODE_CAPSLOCK) caps_held = down;
    if (!down) {
      int key = held_keys[k.scancode];
      if (key >= 0) {
        held_keys[k.scancode] = -1;
        client.release(key);
      }
      if (k.scancode == SDL_SCANCODE_SPACE && !focus) client.set_sustain(false);
      return;
    }
    // global shortcuts
    if (k.key == SDLK_F3) {
      show_stats = !show_stats;
      return;
    }
    if ((k.mod & SDL_KMOD_CTRL) && (k.key == SDLK_EQUALS || k.key == SDLK_PLUS || k.key == SDLK_KP_PLUS ||
                                    k.key == SDLK_MINUS || k.key == SDLK_KP_MINUS || k.key == SDLK_0 || k.key == SDLK_KP_0)) {
      // Ctrl+= / Ctrl+- / Ctrl+0: UI scale, like a browser's zoom
      const bool reset = k.key == SDLK_0 || k.key == SDLK_KP_0;
      const float step = (k.key == SDLK_MINUS || k.key == SDLK_KP_MINUS) ? -0.1f : 0.1f;
      prefs.ui_scale = reset ? 1.f : std::clamp(std::round((prefs.ui_scale + step) * 10) / 10, kUiScaleMin, kUiScaleMax);
      apply_scale();
      save_prefs();
      if (opt.persist) cfg.save();
      return;
    }
    if (!kWeb && (k.key == SDLK_F11 || (k.key == SDLK_RETURN && (k.mod & SDL_KMOD_ALT)))) {  // F11 / Alt+Enter
      prefs.fullscreen = !prefs.fullscreen;
      apply_prefs();
      save_prefs();
      if (opt.persist) cfg.save();
      return;
    }
    if (focus) {
      if (k.key == SDLK_ESCAPE) {
        if (modal == Modal::Login) login_offline();
        else if (focus == &chat_input && !reply.id.empty()) reply = {};  // first Esc cancels the reply
        else set_focus(nullptr);
      } else if (edit_key(k)) {
        // handled
      } else if (k.key == SDLK_RETURN || k.key == SDLK_KP_ENTER) {
        if (focus == &chat_input) submit_chat();
        else submit_modal();
      } else if (k.key == SDLK_TAB) {
        if (!(focus == &chat_input && complete_mention())) set_focus(nullptr);
      }
      return;
    }
    if (k.repeat) return;
    if (k.key == SDLK_RETURN) {
      if (modal == Modal::None) set_focus(&chat_input);
      else if (modal == Modal::Prompt) submit_modal();
      return;
    }
    if (k.key == SDLK_ESCAPE) {
      close_popups();
      return;
    }
    if (modal != Modal::None) return;
    if (k.key == SDLK_TAB && !(k.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI))) {  // dock / undock chat
      set_chat_sidebar(!chat_sidebar);
      return;
    }
    for (const Binding& b : kLayout) {
      if (b.sc != k.scancode) continue;
      int oct = 1 + b.oct;
      if (k.mod & SDL_KMOD_SHIFT) oct++;
      else if (caps_held || (k.mod & SDL_KMOD_CTRL)) oct--;
      else if (k.mod & SDL_KMOD_ALT) oct += 2;
      int idx = (oct + 1) * 12 + semitone(b.note) - 9 + transpose;
      if (idx < 0 || idx >= kNumKeys || held_keys[k.scancode] >= 0) return;
      held_keys[k.scancode] = idx;
      client.press(idx, 0.1f + local_vel_y * 0.6f);  // MPP: velocity from mouse Y
      return;
    }
    switch (k.key) {
      case SDLK_SPACE: client.set_sustain(true); break;
      case SDLK_BACKSPACE:
        client.set_auto_sustain(!client.auto_sustain());
        notify("Auto sustain", client.auto_sustain() ? "on" : "off", 1500);
        break;
      case SDLK_UP: transpose = std::min(transpose + 12, 100); notify_transpose(); break;
      case SDLK_DOWN: transpose = std::max(transpose - 12, -100); notify_transpose(); break;
      case SDLK_RIGHT: transpose = std::min(transpose + 1, 100); notify_transpose(); break;
      case SDLK_LEFT: transpose = std::max(transpose - 1, -100); notify_transpose(); break;
      default: break;
    }
  }

  // like the site: "Transposing", pointing at the MIDI button (ours lives in Settings)
  // ---- MIDI In/Out (like the site's "MIDI Connections" notification) ----
  static std::set<std::string> split_names(const std::string& v) {
    std::set<std::string> out;
    size_t a = 0;
    while (a < v.size()) {
      size_t b = v.find('|', a);
      if (b == std::string::npos) b = v.size();
      if (b > a) out.insert(v.substr(a, b - a));
      a = b + 1;
    }
    return out;
  }
  static std::string join_names(const std::set<std::string>& v) {
    std::string out;
    for (auto& n : v) out += (out.empty() ? "" : "|") + n;
    return out;
  }
  void save_midi() {
    cfg.set("midi_in_off", join_names(midi.inputs_off()));
    cfg.set("midi_out_on", join_names(midi.outputs_on()));
    if (opt.persist) cfg.save();  // right away: a browser tab can be closed at any time
  }
  double midi_scan_t = 0;
  bool midi_dialog_open() const {
    for (auto& n : notices)
      if (n.midi && n.expires > now_ms + 60000) return true;
    return false;
  }
  // sticky: opened from the button (stays until closed); else 4.5 s, like the site
  void show_midi(bool sticky) {
    const double now = Clock::ms();
    for (auto& n : notices)
      if (n.midi) {
        if (sticky || n.expires < now + 60000) n.expires = sticky ? now + 1e12 : now + 4500;
        return;
      }
    Notice n{"MIDI Connections", "", now, sticky ? now + 1e12 : now + 4500, "MIDI-Connections", "#midi-btn"};
    n.midi = true;
    notices.push_back(std::move(n));
  }
  void toggle_midi_dialog() {
    if (midi_dialog_open()) {
      for (auto& n : notices)
        if (n.midi) n.expires = std::min(n.expires, now_ms + 200);
    } else {
      midi.refresh();
      show_midi(true);
    }
  }
  struct MidiOutEv {
    double t;
    uint8_t key;
    float vel;
    bool on;
    bool operator<(const MidiOutEv& o) const { return t > o.t; }
  };
  std::priority_queue<MidiOutEv> midi_out_q;
  // ---- Discord login ----
  // Like the site's "Log in with Discord", but Discord sends the browser back
  // to a listener on 127.0.0.1 (the site's own callback page would use the
  // code itself). The backend redeems the code with redirect_uri = Origin +
  // "/?callback=discord", so that connection's Origin is the local address.
  // MPP.net's Discord app must list that redirect URI for this to work.
  // ---- the antibot agreement ----
  // Before connecting to MPP.net the user has to agree, once, on its own page.
  std::function<void()> after_ack;
  Modal ack_return = Modal::None;  // the modal to go back to (the login screen)
  bool antibot_acked() const { return cfg.get("antibot_ack") == "1"; }
  static bool is_mppnet(const std::string& url) { return url.find("multiplayerpiano.net") != std::string::npos; }
  // Runs `fn` now, or after the user agrees if it connects to MPP.net and they haven't yet.
  void require_ack(const std::string& url, std::function<void()> fn) {
    if (!is_mppnet(url) || antibot_acked()) return fn();
    after_ack = std::move(fn);
    ack_return = modal;
    open_modal(Modal::Antibot);
    set_focus(nullptr);  // keys don't go to a field hidden behind it
  }
  void show_antibot_page() {  // Settings -> Account: read it again
    after_ack = nullptr;
    ack_return = Modal::None;
    open_modal(Modal::Antibot);
  }

  int discord_port() const { return std::clamp(std::atoi(cfg.get("discord_port", "53134").c_str()), 1024, 65535); }
  void start_discord_login() {
    if (!antibot_acked()) {  // Discord login is for MPP.net
      require_ack("multiplayerpiano.net", [this] { start_discord_login(); });
      return;
    }
    const int port = discord_port();
    if (!oauth.start(port)) {
      discord_status = "Could not listen for the Discord login (" + oauth.error() + ").";
      return;
    }
    const std::string id = cfg.get("discord_client_id", "926633278100877393");  // the site's public client id
    const std::string url = "https://discord.com/api/oauth2/authorize?client_id=" + OAuthLocal::url_encode(id) +
                            "&redirect_uri=" + OAuthLocal::url_encode(OAuthLocal::redirect_uri(port)) +
                            "&response_type=code&scope=" + OAuthLocal::url_encode("identify email");
    if (!SDL_OpenURL(url.c_str())) {
      oauth.stop();
      discord_status = std::string("Could not open your browser: ") + SDL_GetError();
      return;
    }
    discord_waiting = true;
    discord_started = Clock::ms();
    discord_status = "Waiting for Discord in your browser...";
  }
  void cancel_discord_login(std::string why = {}) {
    oauth.stop();
    discord_waiting = false;
    discord_status = std::move(why);
  }
  void discord_tick(double now) {
    if (!discord_waiting) return;
    if (auto err = oauth.take_error()) return cancel_discord_login("Discord login cancelled (" + *err + ").");
    if (now - discord_started > 5 * 60 * 1000) return cancel_discord_login("Discord login timed out.");
    auto code = oauth.take_code();
    if (!code) return;
    cancel_discord_login();
    auto o = client.options();
    if (modal == Modal::Login && !f_url.empty()) o.url = f_url;
    o.discord_code = *code;
    o.origin = OAuthLocal::origin(discord_port());
    o.token.clear();  // the server sends this account's token back; on_token saves it
    remember_token = modal == Modal::Login ? f_remember : true;
    cfg.set("url", o.url);
    if (opt.persist) cfg.save();
    if (modal == Modal::Login) {
      modal = Modal::None;
      set_focus(nullptr);
    }
    client.add_system_line("Logging in with Discord...");
    client.connect(o);
  }

  // The big red antibot notice (login screen, Account settings). Returns its height.
  float antibot_warning(float x, float y, float w, bool draw = true) {
    static constexpr const char* kTitle = "⚠  Antibot warning — read before connecting to MPP.net";
    static constexpr const char* kBody =
        kWeb ? "MPP.net automatically bans accounts that connect without passing its browser check, unless staff "
               "have given them permission (a 24-hour ban for \"using bots outside of a browser without "
               "authorization\"). Running in a browser is not enough: only the official site's code answers that "
               "check, and vibempp does not answer it or try to get around it, even here. It also connects from "
               "this page's address instead of multiplayerpiano.net. To MPP.net it looks like a bot client, the "
               "same as vibempp's desktop app. Unless MPP.net staff have given your account special permission to "
               "use third-party clients, connecting with vibempp may get your account banned.\n"
               "vibempp and its authors are not responsible for any ban you get by using it. Use it at your own risk."
             : "MPP.net automatically bans accounts that connect from outside a web browser without staff permission "
               "(a 24-hour ban for \"using bots outside of a browser without authorization\"). vibempp is not a browser "
               "and does not get around this check. Unless MPP.net staff have given your account special permission to "
               "use third-party clients, connecting with vibempp may get your account banned.\n"
               "vibempp and its authors are not responsible for any ban you get by using it. Use it at your own risk.";
    const float pad = S(10), tw = w - 2 * pad;
    const float th = text.measure(Font::Bold, kTitle, int(tw)).h, bh = text.measure(Font::Small, kBody, int(tw)).h;
    const float h = pad + th + S(6) + bh + pad;
    if (!draw) return h;
    const FRect r{x, y, w, h};
    batch.rrect(r, S(6), {0x8a, 0x10, 0x14, 235});
    batch.rring(r, S(6), std::max(1.f, S(1.5f)), {0xff, 0x45, 0x45, 255});
    batch.flush(ren);
    Text::NoShadow ns(text);
    text.draw(Font::Bold, kTitle, x + pad, y + pad, {0xff, 0xff, 0xff, 255}, int(tw));
    text.draw(Font::Small, kBody, x + pad, y + pad + th + S(6), {0xff, 0xe4, 0xe4, 255}, int(tw));
    return h;
  }

  // The agreement page: the warning, a gray "Yes, I am aware", and a big green
  // "No" that does nothing (as asked: agreeing is the only way on).
  void draw_antibot_page() {
    const float ap = appear(modal_open_t, 220);
    batch.rect(0, 0, float(W), float(H), {0, 0, 0, uint8_t(190 * ap)});
    batch.flush(ren);
    const float w = std::min(S(560), float(W) - S(24));
    const float warn_h = antibot_warning(0, 0, w, false);
    const float bh = S(40), gap = S(18);
    const float total = warn_h + gap + bh;
    const float x = (float(W) - w) / 2, y0 = std::max(S(12), (float(H) - total) / 2) + (1 - ap) * S(20);
    antibot_warning(x, y0, w);
    const float by = y0 + warn_h + gap;
    // gray, plain, on the left
    const FRect yes{x, by, w * 0.42f, bh};
    {
      const bool h = hit(yes, ModalL);
      const float k = hover_k(yes, h, 31);
      batch.rrect(yes, S(5), mix(Rgba{0x55, 0x55, 0x58, 255}, Rgba{0x66, 0x66, 0x6a, 255}, k));
      batch.flush(ren);
      Text::NoShadow ns(text);
      const auto ts = text.measure(Font::Normal, "Yes, I am aware");
      text.draw(Font::Normal, "Yes, I am aware", yes.x + (yes.w - ts.w) / 2, yes.y + (yes.h - ts.h) / 2,
                {0xdd, 0xdd, 0xdd, 255});
      if (clicked(yes, ModalL)) {
        cfg.set("antibot_ack", "1");
        if (opt.persist) cfg.save();
        auto fn = std::move(after_ack);
        after_ack = nullptr;
        if (ack_return != Modal::None) open_modal(ack_return);
        else {
          modal = Modal::None;
          set_focus(nullptr);
        }
        if (ack_return == Modal::Login) set_focus(&f_token);
        ack_return = Modal::None;
        if (fn) fn();
        return;
      }
    }
    // big, bright green, on the right: hover and press feedback, no effect
    const FRect no{x + w * 0.46f, by, w * 0.54f, bh};
    {
      const bool h = hit(no, ModalL);
      const float k = hover_k(no, h, 32);
      const bool down = h && in.held;
      Rgba g = mix(Rgba{0x1f, 0xb3, 0x4a, 255}, Rgba{0x2c, 0xd0, 0x5c, 255}, k);
      if (down) g = {0x18, 0x96, 0x3d, 255};
      batch.rrect({no.x, no.y + S(2), no.w, no.h}, S(6), {0x0b, 0x5a, 0x22, 255});  // a raised edge
      batch.rrect({no.x, no.y + (down ? S(2) : 0), no.w, no.h}, S(6), g);
      batch.flush(ren);
      Text::NoShadow ns(text);
      const auto ts = text.measure(Font::Large, "No");
      text.draw(Font::Large, "No", no.x + (no.w - ts.w) / 2, no.y + (down ? S(2) : 0) + (no.h - ts.h) / 2, kWhite);
      (void)clicked(no, ModalL);  // swallowed: it doesn't do anything
    }
    if (in.pressed && !in.consumed) in.consumed = true;  // clicking outside doesn't dismiss it
  }

  void midi_tick(double now) {
    while (!midi_out_q.empty() && midi_out_q.top().t <= now) {
      const auto e = midi_out_q.top();
      midi_out_q.pop();
      midi.send_note(e.key, e.vel, e.on);
    }
    if (midi_out_q.size() > 20000) midi_out_q = {};
    // hot-plug: rescan now and then (more often while the dialog is up)
    if (midi.available() && now - midi_scan_t > (midi_dialog_open() ? 1500 : 3000)) {
      midi_scan_t = now;
      if (midi.refresh()) {
        save_midi();
        show_midi(false);  // like the site on "statechange"
      }
    }
  }

  void notify_transpose() {
    notify("Transposing", "Transpose level: " + std::to_string(transpose), 1500, {}, "#midi-btn");
  }

  void notify(std::string title, std::string body, double ms, std::string id = {}, std::string target = {},
              bool short_ = false) {
    const double now = Clock::ms();
    // replace an existing notice with the same id (server) or title (local, e.g. transpose spam)
    for (auto& n : notices)
      if (id.empty() ? (n.id.empty() && n.title == title) : n.id == id) {
        n.title = std::move(title);
        n.text = std::move(body);
        n.expires = now + ms;
        n.target = std::move(target);
        n.short_ = short_;
        return;
      }
    notices.push_back({std::move(title), std::move(body), now, now + ms, std::move(id), std::move(target), short_});
    if (notices.size() > 6) notices.erase(notices.begin());
  }

  // Screen rects of things a server notification can point at, recorded as they
  // are drawn, keyed by the site's element id.
  std::unordered_map<std::string, FRect> anchors;
  // The site's selector is usually "#some-id"; take the first #id in it and map
  // it onto our element. Unknown selectors give nullopt (top of the screen).
  std::optional<FRect> resolve_target(std::string_view sel) const {
    const auto h = sel.find('#');
    if (h == std::string_view::npos) return std::nullopt;
    size_t e = h + 1;
    while (e < sel.size() && (std::isalnum(uint8_t(sel[e])) || sel[e] == '-' || sel[e] == '_')) e++;
    std::string id(sel.substr(h + 1, e - h - 1));
    static const std::unordered_map<std::string, std::string> alias = {
        {"room-notice", "room"},       {"room-settings", "room-settings-btn"},
        {"synth-btn", "sound-btn"},    {"client-settings-btn", "settings-btn"},
        {"account-btn", "settings-btn"}, {"volume-slider", "volume"},
        {"volume-label", "volume"},    {"chat-input", "chat"},
        {"buttons", "bottom"},         {"keyboard", "piano"},
    };
    if (auto a = alias.find(id); a != alias.end()) id = a->second;
    if (id == "piano") return FRect{px, py, pw, ph};
    if (id == "bottom") return FRect{0, float(H) - S(40), float(W), S(40)};
    if (id == "quota") return FRect{0, float(H) - S(3), float(W), S(3)};
    if (auto it = anchors.find(id); it != anchors.end()) return it->second;
    return std::nullopt;
  }

  void close_popups() {
    if (modal == Modal::Antibot) return;  // only "Yes, I am aware" closes it
    if (modal == Modal::Login) {
      login_offline();
      return;
    }
    if (room_list_open) {
      room_list_open = false;
      client.subscribe_room_list(false);
    }
    sound_list_open = false;
    more_open = false;
    menu_participant.clear();
    modal = Modal::None;
    set_focus(nullptr);
  }

  // "@Name" -> "@<id>" (the wire format the site renders as a mention). The
  // longest participant name that follows the "@" wins; names may contain spaces.
  std::string encode_mentions(const std::string& msg) const {
    std::string out;
    for (size_t i = 0; i < msg.size();) {
      if (msg[i] != '@' || (i + 25 <= msg.size() && chatfmt::is_id(std::string_view(msg).substr(i + 1, 24)))) {
        out += msg[i++];
        continue;
      }
      const Participant* best = nullptr;
      for (auto& up : client.participants()) {
        const std::string& n = up->name;
        if (n.empty() || msg.compare(i + 1, n.size(), n) != 0) continue;
        const size_t after = i + 1 + n.size();
        if (after < msg.size() && std::isalnum(static_cast<unsigned char>(msg[after]))) continue;
        if (!best || n.size() > best->name.size()) best = up.get();
      }
      if (!best) {
        out += msg[i++];
        continue;
      }
      const std::string& id = chatfmt::is_id(best->id) ? best->id : best->user_id;
      out += "@" + id;
      i += 1 + best->name.size();
    }
    return out;
  }

  // Tab in the chat box: complete "@partial" before the caret to a participant name.
  bool complete_mention() {
    edit.clamp(chat_input);
    const size_t at = chat_input.rfind('@', edit.caret ? edit.caret - 1 : 0);
    if (at == std::string::npos || edit.caret == 0) return false;
    const std::string partial = chat_input.substr(at + 1, edit.caret - at - 1);
    if (partial.find(' ') != std::string::npos) return false;
    auto lower = [](std::string v) {
      for (auto& ch : v) ch = char(std::tolower(static_cast<unsigned char>(ch)));
      return v;
    };
    const std::string lp = lower(partial);
    for (auto& up : client.participants()) {
      if (up->id == client.own_id() || up->name.empty()) continue;
      if (lower(up->name).rfind(lp, 0) != 0) continue;
      chat_input.replace(at + 1, partial.size(), up->name + " ");
      edit.caret = edit.anchor = at + 1 + up->name.size() + 1;
      return true;
    }
    return false;
  }

  void submit_chat() {
    if (!chat_input.empty()) {
      const std::string msg = encode_mentions(chat_input);
      if (!dm_target.empty()) client.send_dm(dm_target, msg, reply.id);
      else client.send_chat(msg, reply.id);
    }
    chat_input.clear();
    dm_target.clear();
    reply = {};
    set_focus(nullptr);
  }

  void handle_event(SDL_Event& e) {
    SDL_ConvertEventToRenderCoordinates(ren, &e);
    switch (e.type) {
      case SDL_EVENT_QUIT: running = false; break;
      case SDL_EVENT_KEY_DOWN: key_event(e.key, true); break;
      case SDL_EVENT_KEY_UP: key_event(e.key, false); break;
      case SDL_EVENT_TEXT_INPUT:
        if (focus) {
          edit.clamp(*focus);
          edit.insert(*focus, e.text.text);
        }
        break;
      case SDL_EVENT_MOUSE_MOTION:
        raw_mx = e.motion.x;
        in.mx = e.motion.x - view_off;
        in.my = e.motion.y;
        if (W > 0 && H > 0) {
          const float x = std::clamp(in.mx / float(W) * 100.f, 0.f, 100.f), y = in.my / float(H) * 100.f;
          // others see your cursor move only while Shift is held, if that's set
          if (!prefs.cursor_shift_only || (SDL_GetModState() & SDL_KMOD_SHIFT)) client.move_mouse(x, y);
          local_vel_y = std::clamp(y / 100.f, 0.f, 1.f);
        }
        break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (e.button.button == SDL_BUTTON_RIGHT) {
          raw_mx = e.button.x;
          in.mx = e.button.x - view_off;
          in.my = e.button.y;
          in.rpressed = true;
        }
        if (e.button.button == SDL_BUTTON_LEFT) {
          raw_mx = e.button.x;
          in.mx = e.button.x - view_off;
          in.my = e.button.y;
          in.pressed = in.held = true;
        }
        break;
      case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e.button.button == SDL_BUTTON_LEFT) {
          in.released = true;
          in.held = false;
        }
        break;
      case SDL_EVENT_MOUSE_WHEEL: in.wheel += e.wheel.y; break;
      // SoundFont drag and drop (SDL's browser port does this too: files land in /tmp/filedrop)
      case SDL_EVENT_DROP_BEGIN:
      case SDL_EVENT_DROP_POSITION:
        drag_over = true;
        drag_seen = Clock::ms();
        break;
      case SDL_EVENT_DROP_COMPLETE: drag_over = false; break;
      case SDL_EVENT_DROP_FILE:
        if (e.drop.data) dropped_files.emplace_back(e.drop.data);
        break;
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
        title_alert = false;  // like the site: coming back clears the alert
        break;
      case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
      case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        // the window manager may change it too (its own shortcut): follow it
        prefs.fullscreen = e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
        break;
      case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: apply_scale(); break;
      default: break;
    }
  }

  // ------------------------------------------------------------------ drawing
  // CSS radial-gradient(ellipse at center, color 0%, color2 100%): the
  // ellipse reaches the corners (farthest-corner), so color2 shows fully only
  // there. Drawn as rings of a triangle mesh.
  // ox: where the main view starts (the docked sidebar draws the same gradient
  // shifted, so it runs on unbroken behind its translucent panel)
  void draw_background(float ox = 0) {
    const Rgba c1 = room_color(), c2 = room_color2();
    const float w = float(W), h = float(H), cx = ox + w / 2, cy = h / 2;
    const float rx = w / 2 * float(M_SQRT2), ry = h / 2 * float(M_SQRT2);
    constexpr int kRings = 32, kSegs = 64;
    std::array<float, kSegs> co{}, si{};
    for (int j = 0; j < kSegs; j++) {
      const float a = float(j) / kSegs * 2 * float(M_PI);
      co[size_t(j)] = std::cos(a);
      si[size_t(j)] = std::sin(a);
    }
    const int center = batch.vert(cx, cy, c1);
    int prev = -1;
    for (int k = 1; k <= kRings; k++) {
      const float t = float(k) / kRings;
      const Rgba c = mix(c1, c2, t);
      const int first = batch.vert(cx + rx * t * co[0], cy + ry * t * si[0], c);
      for (int j = 1; j < kSegs; j++) batch.vert(cx + rx * t * co[size_t(j)], cy + ry * t * si[size_t(j)], c);
      for (int j = 0; j < kSegs; j++) {
        const int a = first + j, b = first + (j + 1) % kSegs;
        if (prev < 0) {
          batch.idx.insert(batch.idx.end(), {center, a, b});
        } else {
          const int pa = prev + j, pb = prev + (j + 1) % kSegs;
          batch.idx.insert(batch.idx.end(), {pa, a, b, pa, b, pb});
        }
      }
      prev = first;
    }
    batch.flush(ren);
  }


  void draw_piano(double now) {
    // shadow + frame
    // like the site's canvas: no frame or backing, so a pressed key shows the room behind it
    // the site's keyMovement: floor(1.5% of the white key height), whole pixels
    const float move = std::max(1.f, std::floor(wkh * 0.015f));
    // like the site: straight down on the strike, back up linearly over 100 ms,
    // in whole pixels (so the gap above a pressed key is brief and small)
    auto key_dip = [&](int k) {
      if (prefs.reduce_motion) return 0.f;
      const double dt = now - keys[k].played;
      if (dt < 0 || dt >= 100) return 0.f;
      return std::floor(move * float(1 - dt / 100));
    };
    // pressed keys move down into the canvas's spare room (clipped there, never stretched)
    SDL_Rect prev_clip;
    const bool had_clip = SDL_RenderClipEnabled(ren);
    SDL_GetRenderClipRect(ren, &prev_clip);
    batch.flush(ren);
    // the site's canvas: white keys are 90% of its height, the rest is room
    // for pressed keys and the shadows below them
    const float canvas_h = std::max(wkh + move, std::floor(wkh / 0.9f));
    const SDL_Rect kclip{int(std::floor(px)), int(std::floor(py)), int(std::ceil(pw)), int(std::ceil(canvas_h)) + 1};
    SDL_SetRenderClipRect(ren, &kclip);
    draw_key_shadows(false);
    // white keys
    for (int k = 0; k < kNumKeys; k++) {
      if (is_black_key(k)) continue;
      const FRect& r = key_rect[k];
      const float dy = key_dip(k);
      // like the site: black rounded outline, #eee -> #fff (75%) -> #dad4d4
      Rgba top{0xee, 0xee, 0xee, 255}, midc{0xff, 0xff, 0xff, 255}, bot{0xda, 0xd4, 0xd4, 255};
      // the site's canvas sizes, in device pixels and deliberately not DPI-scaled:
      // a 10 px round-joined stroke (5 px corners) under a fill inset by 2 px
      constexpr float bt = 2, rad = 5;
      const FRect o{r.x, r.y + dy, r.w, r.h};
      batch.rrect(o, rad, {0, 0, 0, 255});
      const FRect f{o.x + bt, o.y + bt, o.w - 2 * bt, o.h - 2 * bt};
      const float y75 = f.y + f.h * 0.75f;
      batch.vgrad(f.x, f.y, f.w, y75 - f.y, top, midc);
      batch.vgrad(f.x, y75, f.w, f.y + f.h - y75, midc, bot);
    }
    // black keys
    draw_key_shadows(true);
    for (int k = 0; k < kNumKeys; k++) {
      if (!is_black_key(k)) continue;
      const FRect& r = key_rect[k];
      const float dy = key_dip(k);
      // like the site: #222 rounded outline, #000 -> #444
      Rgba top{0x00, 0x00, 0x00, 255}, bot{0x44, 0x44, 0x44, 255};
      // site: 8 px round-joined #222 stroke (4 px corners), fill inset 2 px
      constexpr float bt = 2, rad = 4;
      const FRect o{r.x, r.y + dy, r.w, r.h};
      batch.rrect(o, rad, {0x22, 0x22, 0x22, 255});
      batch.vgrad(o.x + bt, o.y + bt, o.w - 2 * bt, o.h - 2 * bt, top, bot);
    }
    // blips: one small square per recent strike
    for (int k = 0; k < kNumKeys; k++) {
      KeyVis& kv = keys[k];
      if (!kv.n) continue;
      const FRect& r = key_rect[k];
      const bool blk = is_black_key(k);
      const float bw = std::floor(r.w * 0.7f), bh = std::floor(bw * 0.8f);
      float y = blk ? r.y + r.h - bh * 1.5f : r.y + r.h - bh * 1.2f;
      int live = 0;
      // like the site: oldest at the bottom, newer ones stacked above it (so the
      // faded ones sit low); expired ones drop out and the rest move down
      for (int i = kv.n - 1; i >= 0; i--) {
        const Blip& b = kv.blips[(kv.head + kv.blips.size() - 1 - size_t(i)) % kv.blips.size()];
        const double age = now - b.t;
        if (age > 1000 || age < 0) continue;
        live++;
        batch.rect(r.x + (r.w - bw) / 2, y, bw, bh, with_alpha(b.c, 0.9f - float(age) / 1000.f * 0.9f));
        y -= std::floor(bh * 1.1f);
      }
      if (!live) kv.n = 0;
    }
    batch.flush(ren);
    SDL_SetRenderClipRect(ren, had_clip ? &prev_clip : nullptr);
    if (prefs.piano_notes) {  // note names, like the site's "Show piano notes"
      static const char* kNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
      const float lh = text.line_height(Font::Small);
      for (int k = 0; k < kNumKeys; k++) {
        const int midi = k + 21, pc = midi % 12, oct = midi / 12 - 1;
        const FRect& r = key_rect[k];
        const bool black = is_black_key(k);
        if (black && r.w < S(12)) continue;
        std::string nm = black ? std::string(kNames[pc]).substr(0, 1) + "#" : kNames[pc] + std::to_string(oct);
        const float tw = text.measure(Font::Small, nm).w;
        if (tw > r.w + S(4)) nm = kNames[pc], nm.resize(black ? 2 : 1);
        const float w2 = text.measure(Font::Small, nm).w;
        const float ty = black ? r.y + r.h - lh - S(4) : r.y + r.h - lh - S(6);
        text.draw(Font::Small, nm, r.x + (r.w - w2) / 2, ty,
                  black ? Rgba{0xee, 0xee, 0xee, 220} : Rgba{0x55, 0x55, 0x55, 230});
      }
    }
  }

  // Snow after tsparticles' "snow" preset: dense round flakes falling down
  // with a wobble, at random depths (zIndex 0..100 with opacity/size/velocity
  // rates), so far flakes are small, faint and slow.
  // Like the site: in a room named "spin" (or ".../spin") the piano turns once a second.
  float piano_spin_deg() const {
    if (!client.online() || prefs.reduce_motion) return 0;
    std::string id = client.channel().id;
    for (char& c : id) c = char(std::tolower(uint8_t(c)));
    const bool spin = id == "spin" || (id.size() >= 5 && id.compare(id.size() - 5, 5, "/spin") == 0);
    if (!spin) return 0;
    return float(std::fmod(now_ms / 1000.0, 1.0) * 360.0);
  }

  float piano_vis = 1;  // "Hide piano" fade: 1 shown .. 0 hidden
  void draw_piano_spun(double now) {
    // fade in/out over ~300 ms when "Hide piano" changes
    const float want = prefs.piano_hide ? 0.f : 1.f;
    if (prefs.reduce_motion) piano_vis = want;
    else if (piano_vis < want) piano_vis = std::min(want, piano_vis + anim_dt / 0.3f);
    else if (piano_vis > want) piano_vis = std::max(want, piano_vis - anim_dt / 0.3f);
    if (piano_vis <= 0) return;
    const float a = piano_spin_deg();
    if (a == 0 && piano_vis >= 1) return draw_piano(now);
    if (!piano_tex || piano_tex_w != W || piano_tex_h != H) {
      if (piano_tex) SDL_DestroyTexture(piano_tex);
      piano_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, W, H);
      piano_tex_w = W;
      piano_tex_h = H;
      if (piano_tex) SDL_SetTextureBlendMode(piano_tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    }
    if (!piano_tex) return draw_piano(now);
    SDL_Texture* prev = SDL_GetRenderTarget(ren);
    SDL_SetRenderTarget(ren, piano_tex);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_RenderClear(ren);
    draw_piano(now);
    batch.flush(ren);
    SDL_SetRenderTarget(ren, prev);
    SDL_FRect d{0, 0, float(W), float(H)};
    SDL_FPoint c{px + pw / 2, py + ph / 2};
    // premultiplied: scale color and alpha together
    const float e = piano_vis * piano_vis * (3 - 2 * piano_vis);
    SDL_SetTextureColorModFloat(piano_tex, e, e, e);
    SDL_SetTextureAlphaModFloat(piano_tex, e);
    SDL_RenderTextureRotated(ren, piano_tex, nullptr, &d, a, &c, SDL_FLIP_NONE);
  }

  // The site's #room-notice: one line per restrictive room setting, centered
  // 20% down, 20 px text at 50% opacity, fading in/out over a second.
  std::vector<std::string> room_notice_lines;
  float room_notice_k = 0;
  void draw_room_notice() {
    std::vector<std::string> lines;
    if (client.online()) {
      const auto& cs = client.channel().settings;
      if (cs.crownsolo) lines.push_back("This room is set to \"only the owner can play.\"");
      if (cs.no_cussing) lines.push_back("This room is set to \"no cussing.\"");
      if (cs.lyrical_notes) lines.push_back("This room is set to \"lyrical notes.\"");
    }
    if (!lines.empty()) room_notice_lines = lines;  // keep the old text while fading out
    const float tgt = lines.empty() ? 0.f : 1.f;
    if (prefs.reduce_motion) room_notice_k = tgt;
    else room_notice_k = tgt > room_notice_k ? std::min(tgt, room_notice_k + real_dt)
                                             : std::max(tgt, room_notice_k - real_dt);  // 1000 ms
    if (room_notice_k <= 0 || room_notice_lines.empty()) return;
    const float t = room_notice_k, ease = t * t * (3 - 2 * t);  // CSS "ease"-like
    const Rgba c = with_alpha(kWhite, 0.5f * ease);
    const float lh = text.line_height(Font::Large);
    // the site's spot (20% down, plus the <p>'s 1em margin), lifted above the
    // piano when it would run into the keys (ours sits higher than the site's)
    const float block = float(room_notice_lines.size()) * (lh + S(20)) - S(20);
    float y = float(H) * 0.2f + S(20);
    if (!prefs.piano_hide && y + block > py - S(12)) y = std::max(S(40), py - S(12) - block);
    for (auto& l : room_notice_lines) {
      const float w = text.measure(Font::Large, l).w;
      text.draw(Font::Large, l, (float(W) - w) / 2, y, c);
      y += lh + S(20);
    }
  }

  void draw_snow() {
    if (!prefs.snowflakes) {
      flakes.clear();
      return;
    }
    static std::mt19937 rr(1234);
    std::uniform_real_distribution<float> u(0, 1);
    auto spawn = [&](bool anywhere) {
      Flake f;
      f.z = u(rr);
      f.x = u(rr) * float(W);
      f.y = anywhere ? u(rr) * float(H) : -S(12);
      f.wob = u(rr) * 6.2832f;
      f.wob_sp = 1.5f + u(rr) * 2.f;
      f.drift = (u(rr) - 0.5f) * 12.f;
      return f;
    };
    // the preset's density: 400 particles per 800x800 css px, scaled down a bit for a window
    const float area = (float(W) / S(1)) * (float(H) / S(1));
    const size_t want = size_t(std::clamp(area / 2400.f, 60.f, 700.f));
    if (flakes.size() != want) {
      while (flakes.size() < want) flakes.push_back(spawn(true));
      flakes.resize(want);
      // far ones first so near flakes draw on top
      std::sort(flakes.begin(), flakes.end(), [](const Flake& a, const Flake& b) { return a.z < b.z; });
    }
    const float dt = real_dt;
    for (Flake& f : flakes) {
      const float zf = 0.25f + 0.75f * f.z;
      const float speed = S(120) * zf * (prefs.reduce_motion ? 0.3f : 1.f);  // ~2 px/frame at 60 fps up front
      f.y += speed * dt;
      f.wob += f.wob_sp * dt;
      f.x += S(f.drift) * zf * dt;
      const float r = S(0.7f + 2.1f * f.z * f.z);  // up to ~5.6 px across
      if (f.y - r > float(H) || f.x < -S(20) || f.x > float(W) + S(20)) {
        const float z = f.z;
        f = spawn(false);
        f.z = z;  // keep the depth order
      }
      const float wx = f.x + std::cos(f.wob) * S(10) * zf;  // wobble distance 10
      const float a = 0.15f + 0.75f * f.z;
      // one textured quad per flake (a pre-rendered soft disc), all in one draw call
      const SDL_FColor c{1, 1, 1, a};
      const int b = int(snow_v.size());
      snow_v.push_back({{wx - r, f.y - r}, c, {0, 0}});
      snow_v.push_back({{wx + r, f.y - r}, c, {1, 0}});
      snow_v.push_back({{wx + r, f.y + r}, c, {1, 1}});
      snow_v.push_back({{wx - r, f.y + r}, c, {0, 1}});
      snow_i.insert(snow_i.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
    }
    if (!snow_tex) make_snow_tex();
    if (snow_tex && !snow_v.empty())
      SDL_RenderGeometry(ren, snow_tex, snow_v.data(), int(snow_v.size()), snow_i.data(), int(snow_i.size()));
    snow_v.clear();
    snow_i.clear();
  }
  std::vector<SDL_Vertex> snow_v;
  std::vector<int> snow_i;
  SDL_Texture* snow_tex = nullptr;
  // The site's key shadows: a key-sized rectangle blurred like canvas
  // shadowBlur (Gaussian, sigma = blur / 2), white so color/alpha mod tint it.
  struct SoftRect {
    SDL_Texture* tex = nullptr;
    int w = 0, h = 0, pad = 0;
    float sigma = 0;
  };
  SoftRect key_shadow[2];  // white, black
  const SoftRect& soft_rect(int which, int w, int h, float sigma) {
    SoftRect& sr = key_shadow[which];
    if (sr.tex && sr.w == w && sr.h == h && sr.sigma == sigma) return sr;
    if (sr.tex) SDL_DestroyTexture(sr.tex);
    sr = {nullptr, w, h, int(std::ceil(sigma * 3)), sigma};
    const int tw = w + 2 * sr.pad, th = h + 2 * sr.pad;
    // separable: alpha(x, y) = coverage of [0, w) blurred in x times [0, h) in y
    auto profile = [&](int n, int len) {
      std::vector<float> v(static_cast<size_t>(n));
      const float k = 1.f / (sigma * float(M_SQRT2));
      for (int i = 0; i < n; i++) {
        const float c = float(i - sr.pad) + 0.5f;
        v[size_t(i)] = sigma <= 0 ? (c >= 0 && c < float(len) ? 1.f : 0.f)
                                  : 0.5f * (std::erf(c * k) - std::erf((c - float(len)) * k));
      }
      return v;
    };
    const auto px_ = profile(tw, w), py_ = profile(th, h);
    std::vector<uint32_t> pix(size_t(tw) * size_t(th));
    for (int y = 0; y < th; y++)
      for (int x = 0; x < tw; x++) {
        const auto a = uint32_t(std::lround(std::clamp(px_[size_t(x)] * py_[size_t(y)], 0.f, 1.f) * 255));
        pix[size_t(y) * size_t(tw) + size_t(x)] = (a << 24) | 0xffffffu;  // ARGB8888
      }
    sr.tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, tw, th);
    if (sr.tex) {
      SDL_UpdateTexture(sr.tex, nullptr, pix.data(), tw * 4);
      SDL_SetTextureBlendMode(sr.tex, SDL_BLENDMODE_BLEND);
      SDL_SetTextureColorMod(sr.tex, 0, 0, 0);
      SDL_SetTextureAlphaMod(sr.tex, 128);  // rgba(0, 0, 0, 0.5)
    }
    return sr;
  }
  // Like the site's prerenderShadows(): every key of one layer, offset down by
  // the key travel (black keys also right), drawn under that layer. They stay
  // put when a key is pressed, as on the site.
  void draw_key_shadows(bool black) {
    const float wkh_px = wkh;
    const float sm = std::max(1.f, std::floor(wkh_px * 0.015f));  // the site's keyMovement
    int w = 0, h = 0;
    for (int k = 0; k < kNumKeys; k++)
      if (is_black_key(k) == black) {
        w = int(std::lround(key_rect[k].w));
        h = int(std::lround(key_rect[k].h));
        break;
      }
    if (w <= 1 || h <= 1) return;
    const SoftRect& sr = soft_rect(black ? 1 : 0, w - 1, h - 1, sm * 3 / 2);  // inset by the 1 px line, like the site
    if (!sr.tex) return;
    batch.flush(ren);
    for (int k = 0; k < kNumKeys; k++) {
      if (is_black_key(k) != black) continue;
      const FRect& r = key_rect[k];
      const SDL_FRect d{r.x + 0.5f - float(sr.pad) + (black ? sm : 0), r.y + 0.5f - float(sr.pad) + sm,
                        r.w - 1 + 2 * float(sr.pad), r.h - 1 + 2 * float(sr.pad)};
      SDL_RenderTexture(ren, sr.tex, nullptr, &d);
    }
  }
  // A white disc with a one-texel soft edge, drawn small for every flake.
  void make_snow_tex() {
    constexpr int N = 8;  // small, so linear sampling at flake sizes (1-6 px) stays smooth
    SDL_Surface* sf = SDL_CreateSurface(N, N, SDL_PIXELFORMAT_RGBA32);
    if (!sf) return;
    auto* px = static_cast<uint8_t*>(sf->pixels);
    const float c = N / 2.f, rad = N / 2.f - 1;
    for (int y = 0; y < N; y++)
      for (int x = 0; x < N; x++) {
        const float d = std::hypot(x + 0.5f - c, y + 0.5f - c);
        const float cov = std::clamp(rad - d + 0.5f, 0.f, 1.f);
        uint8_t* p = px + y * sf->pitch + x * 4;
        p[0] = p[1] = p[2] = 255;
        p[3] = uint8_t(std::lround(255 * cov));
      }
    snow_tex = SDL_CreateTextureFromSurface(ren, sf);
    SDL_DestroySurface(sf);
    if (snow_tex) {
      SDL_SetTextureBlendMode(snow_tex, SDL_BLENDMODE_BLEND);
      SDL_SetTextureScaleMode(snow_tex, SDL_SCALEMODE_LINEAR);
    }
  }


  SiteImg load_site_img(const char* name) {
    SiteImg im;
    if (site_dir.empty()) return im;
    const std::string path = site_dir + "/" + name;
    SDL_Surface* s = SDL_LoadPNG(path.c_str());
    if (!s) return im;
    im.t = SDL_CreateTextureFromSurface(ren, s);
    im.w = float(s->w);
    im.h = float(s->h);
    SDL_DestroySurface(s);
    if (im.t) SDL_SetTextureScaleMode(im.t, SDL_SCALEMODE_PIXELART);
    return im;
  }
  static SiteImg load_png(SDL_Renderer* r, const std::string& path) {
    SiteImg im;
    SDL_Surface* sf = SDL_LoadPNG(path.c_str());
    if (!sf) return im;
    im.t = SDL_CreateTextureFromSurface(r, sf);
    im.w = float(sf->w);
    im.h = float(sf->h);
    SDL_DestroySurface(sf);
    if (im.t) SDL_SetTextureScaleMode(im.t, SDL_SCALEMODE_PIXELART);
    return im;
  }
  std::string home_path(const char* rel) const {
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/" + rel : std::string();
  }
  // mpp-icons: every PNG in the folder (16x16 pixel art), by name
  void load_icons() {
    std::string dir = cfg.get("icons_dir");
    if (dir.empty()) dir = kWeb ? "/assets/icons" : home_path("Documents/mpp-icons");
    for (const char* n : {"new-room", "play-alone", "midi-in-out", "room-settings", "get-crown", "clear-chat", "vanish",
                          "client-settings", "piano", "sound-select", "chat", "synth", "volume", "account", "misc",
                          "midi", "rules", "language"}) {
      SiteImg im = load_png(ren, dir + "/" + n + ".png");
      if (im) icons[n] = im;
    }
  }
  const SiteImg* icon(const char* name) const {
    if (!prefs.button_icons) return nullptr;
    auto it = icons.find(name);
    return it == icons.end() ? nullptr : &it->second;
  }
  const SiteImg* bar_icon(const BarItem& it) const {
    if (it.id && std::string_view(it.id) == "sound-btn") {
      if (const SiteImg* ic = icon("sound-select")) return ic;
      return note_icon();  // drawn: fonts' ♪ glyphs sit at very different heights
    }
    return bar_icon(it.label);
  }
  // An eighth note (♪) drawn into a texture at the button's pixel size, so it
  // looks the same everywhere (Noto's ♪, used in the browser, sits on the baseline).
  mutable SiteImg note_img;
  mutable int note_img_px = 0;
  const SiteImg* note_icon() const {
    const int px = std::max(8, int(std::lround(S(16))));
    if (px == note_img_px && note_img.t) return &note_img;
    if (note_img.t) SDL_DestroyTexture(note_img.t);
    note_img = {};
    note_img_px = px;
    SDL_Surface* s = SDL_CreateSurface(px, px, SDL_PIXELFORMAT_RGBA32);
    if (!s) return nullptr;
    // shape on a 16x16 grid: tilted oval head, stem, curved flag
    auto inside = [](float x, float y) {
      const float a = -0.38f, c = std::cos(a), sn = std::sin(a);
      const float dx = x - 6.0f, dy = y - 12.2f, ex = dx * c + dy * sn, ey = -dx * sn + dy * c;
      if (ex * ex / (3.2f * 3.2f) + ey * ey / (2.2f * 2.2f) <= 1) return true;
      if (x >= 8.15f && x <= 9.4f && y >= 1.6f && y <= 12.0f) return true;
      for (int i = 0; i <= 32; i++) {
        const float t = float(i) / 32, u = 1 - t;
        const float bx = u * u * 8.8f + 2 * u * t * 14.6f + t * t * 12.6f;
        const float by = u * u * 2.1f + 2 * u * t * 4.6f + t * t * 10.0f;
        const float r = 1.1f - 0.6f * t;
        if ((x - bx) * (x - bx) + (y - by) * (y - by) <= r * r) return true;
      }
      return false;
    };
    const float g = 16.f / float(px);
    for (int py = 0; py < px; py++) {
      uint8_t* row = static_cast<uint8_t*>(s->pixels) + py * s->pitch;
      for (int pxx = 0; pxx < px; pxx++) {
        int hits = 0;  // 4x4 supersampling
        for (int sy = 0; sy < 4; sy++)
          for (int sx = 0; sx < 4; sx++)
            hits += inside((float(pxx) + (float(sx) + 0.5f) / 4) * g, (float(py) + (float(sy) + 0.5f) / 4) * g);
        row[pxx * 4 + 0] = row[pxx * 4 + 1] = row[pxx * 4 + 2] = 255;
        row[pxx * 4 + 3] = uint8_t(hits * 255 / 16);
      }
    }
    note_img.t = SDL_CreateTextureFromSurface(ren, s);
    SDL_DestroySurface(s);
    note_img.w = note_img.h = 16;  // logical size: blit() scales by S(), i.e. 1:1 pixels
    return note_img.t ? &note_img : nullptr;
  }
  const SiteImg* bar_icon(std::string_view label) const {
    if (!prefs.button_icons) return nullptr;
    struct M {
      const char* prefix;
      const char* icon;
    };
    static constexpr M kMap[] = {{"New Room", "new-room"},     {"Play Alone", "play-alone"}, {"Go Online", "play-alone"},
                                 {"MIDI", "midi-in-out"},      {"Room Settings", "room-settings"},
                                 {"Drop Crown", "get-crown"},  {"Get Crown", "get-crown"},   {"Clear Chat", "clear-chat"},
                                 {"Vanish", "vanish"},         {"Unvanish", "vanish"},       {"Settings", "client-settings"},
                                 {"Sustain", "piano"},         {"♪", "sound-select"}};
    for (const auto& m : kMap)
      if (label.starts_with(m.prefix)) return icon(m.icon);
    return nullptr;
  }

  // hats.yml is "id: Name" per line; only hats with a PNG in assets/ are offered
  void load_hats() {
    hats_dir = cfg.get("hats_dir");
    if (hats_dir.empty()) hats_dir = kWeb ? "/assets/hats" : home_path("source/repos/hats");
    std::ifstream f(hats_dir + "/hats.yml");
    std::string line;
    while (std::getline(f, line)) {
      if (line.empty() || line[0] == '#') continue;
      const auto c = line.find(':');
      if (c == std::string::npos) continue;
      std::string id = line.substr(0, c), name = line.substr(c + 1);
      auto trim = [](std::string& v) {
        const auto b = v.find_first_not_of(" \t\r\"'"), e = v.find_last_not_of(" \t\r\"'");
        v = b == std::string::npos ? std::string() : v.substr(b, e - b + 1);
      };
      trim(id);
      trim(name);
      if (valid_hat_id(id) && !hat_path(id).empty()) hat_list.push_back({id, name.empty() ? id : name});
    }
    my_hat = cfg.get("hat");
    for (const auto& id : split_names(cfg.get("drawing_mutes"))) drawing_mutes.insert(id);
    if (!valid_hat_id(my_hat)) my_hat.clear();
  }
  // ids arrive from the network: letters, digits, _ and - only (no paths)
  static bool valid_hat_id(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    return true;
  }
  // like the hats server: <id>.png, else the first file starting with the id
  std::string hat_path(const std::string& id) const {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(hats_dir) / "assets";
    std::error_code ec;
    if (fs::exists(dir / (id + ".png"), ec)) return (dir / (id + ".png")).string();
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir, ec))
      if (e.path().extension() == ".png") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());
    for (const auto& n : names)
      if (n.starts_with(id)) return (dir / (n + ".png")).string();
    return {};
  }
  const SiteImg* hat_image(const std::string& id) const {
    if (!valid_hat_id(id)) return nullptr;
    auto it = hat_tex.find(id);
    if (it == hat_tex.end()) {
      const std::string p = hat_path(id);
      it = hat_tex.emplace(id, p.empty() ? SiteImg{} : load_png(ren, p)).first;
    }
    return it->second ? &it->second : nullptr;
  }
  const SiteImg* hat_of(const std::string& participant_id) const {
    if (hat_list.empty() && hat_tex.empty()) return nullptr;
    if (participant_id == client.own_id()) return my_hat.empty() ? nullptr : hat_image(my_hat);
    auto it = part_hats.find(participant_id);
    return it == part_hats.end() ? nullptr : hat_image(it->second);
  }
  bool hats_on() const { return !hat_list.empty(); }

  // ---- join/leave fades: like the site, names and cursors fade in over 2 s
  // when someone joins and fade out over 2 s when they leave. Not when you
  // switch rooms (or reconnect): the room's people are just there. ----
  static constexpr double kPartFadeMs = 2000;
  std::unordered_map<std::string, double> joined_at;  // participant id -> when first seen
  struct Ghost {                                      // someone who left, fading out
    Participant p;
    std::string hat;  // their hat id, if any
    size_t index;     // where they were in the list
    double left;
  };
  std::vector<Ghost> ghosts;
  std::string fade_room;  // the room whose people are known (empty: none yet)
  struct Shown {
    const Participant* p;
    float a;           // 0..1
    const Ghost* ghost;  // set for those who left
  };
  void part_left(const Participant& p) {
    joined_at.erase(p.id);
    // a room switch or a disconnect: no fade
    if (!client.online() || fade_room.empty() || client.channel().id != fade_room) {
      ghosts.clear();
      if (!client.online()) fade_room.clear();
      return;
    }
    if (p.id == client.own_id()) return;
    size_t idx = 0;
    const auto& ppl = client.participants();
    while (idx < ppl.size() && ppl[idx].get() != &p) idx++;
    std::string hat;
    if (auto it = part_hats.find(p.id); it != part_hats.end()) hat = it->second;
    std::erase_if(ghosts, [&](const Ghost& g) { return g.p.id == p.id; });
    ghosts.push_back({p, hat, idx, now_ms});
  }
  void part_channel() {
    if (client.channel().id == fade_room) return;  // same room: an update
    fade_room = client.channel().id;
    ghosts.clear();
    joined_at.clear();
    for (auto& up : client.participants()) joined_at[up->id] = -1e9;  // already here
  }
  // Everyone to draw, in list order, with their fade; those leaving stay where they were.
  std::vector<Shown> shown_participants() {
    if (!client.online()) fade_room.clear();
    const auto& ppl = client.participants();
    std::erase_if(ghosts, [&](const Ghost& g) { return now_ms - g.left >= kPartFadeMs; });
    std::vector<Shown> out;
    out.reserve(ppl.size() + ghosts.size());
    for (auto& up : ppl) {
      const Participant& p = *up;
      auto it = joined_at.find(p.id);
      if (it == joined_at.end()) {
        double t0 = now_ms;
        // back while still fading out: fade in from there
        if (auto g = std::find_if(ghosts.begin(), ghosts.end(), [&](const Ghost& g) { return g.p.id == p.id; });
            g != ghosts.end()) {
          t0 -= (1 - (now_ms - g->left) / kPartFadeMs) * kPartFadeMs;
          ghosts.erase(g);
        }
        it = joined_at.emplace(p.id, fade_room.empty() ? -1e9 : t0).first;
      }
      const float a = float(std::clamp((now_ms - it->second) / kPartFadeMs, 0.0, 1.0));
      out.push_back({&p, a, nullptr});
    }
    for (const Ghost& g : ghosts) {
      const float a = float(std::clamp(1 - (now_ms - g.left) / kPartFadeMs, 0.0, 1.0));
      out.insert(out.begin() + std::min(g.index, out.size()), Shown{&g.p, a, &g});
    }
    return out;
  }
  const SiteImg* hat_of(const Shown& s) const {
    if (!s.ghost) return hat_of(s.p->id);
    return s.ghost->hat.empty() || !hats_on() ? nullptr : hat_image(s.ghost->hat);
  }
  void broadcast_hat() {
    if (!hats_on() || my_hat.empty() || !client.online()) return;
    // "m" like the script's queries (its receivers read data.m), "evtn" like its own sends
    client.send_custom(R"({"m":"hat_change","evtn":"hat_change","hat":")" + my_hat + "\"}");
  }
  void set_my_hat(const std::string& id) {
    my_hat = id;
    cfg.set("hat", id);
    if (opt.persist) cfg.save();
    broadcast_hat();
  }
  // ---- drawings ---------------------------------------------------------------
  void on_drawboard(const std::string& from, const std::string& json) {
    if (!prefs.drawings || from.empty() || is_me(from)) return;  // ours are drawn as we make them
    simdjson::dom::parser jp;
    simdjson::dom::object o;
    std::string_view b64;
    if (jp.parse(json).get(o) || o["drawboard"].get_string().get(b64)) return;
    std::vector<drawboard::Op> ops;
    if (!drawboard::decode(drawboard::base64_decode(b64), ops)) return;
    const Participant* sender = find_any(from);
    const std::string owner = sender ? sender->id : from;
    const bool bot = sender && is_bot(*sender);
    const double now = Clock::ms();
    for (auto& op : ops) {
      if (op.delay <= 0) board.apply(op, owner, bot, now);
      else if (draw_pending.size() < 20000) draw_pending.push_back({now + op.delay, std::move(op), owner, bot});
    }
  }
  bool drawing_muted(const std::string& owner) const {
    if (drawing_mutes.empty()) return false;
    if (drawing_mutes.count(owner)) return true;
    const Participant* p = find_any(owner);
    return p && (drawing_mutes.count(p->user_id) || drawing_mutes.count(p->id));
  }
  void set_drawing_muted(const Participant& p, bool muted) {
    const std::string& key = p.user_id.empty() ? p.id : p.user_id;
    if (muted) drawing_mutes.insert(key);
    else {
      drawing_mutes.erase(p.user_id);
      drawing_mutes.erase(p.id);
    }
    std::string list;
    for (const auto& id : drawing_mutes) list += (list.empty() ? "" : ",") + id;
    cfg.set("drawing_mutes", list);
    if (opt.persist) cfg.save();
  }
  void drawings_off() {
    board.clear();
    draw_pending.clear();
    draw_out.take();
    draw_active = false;
    for (auto& [id, t] : draw_text_cache) SDL_DestroyTexture(t.tex);
    draw_text_cache.clear();
  }
  void draw_tick(double now) {
    if (!prefs.drawings) {
      if (!board.shapes().empty() || !draw_pending.empty()) drawings_off();
      return;
    }
    if (client.online()) client.subscribe_custom(true);
    if (!draw_pending.empty()) {
      std::stable_sort(draw_pending.begin(), draw_pending.end(), [](auto& a, auto& b) { return a.at < b.at; });
      size_t n = 0;
      for (; n < draw_pending.size() && draw_pending[n].at <= now; n++)
        board.apply(draw_pending[n].op, draw_pending[n].owner, draw_pending[n].bot, now);
      draw_pending.erase(draw_pending.begin(), draw_pending.begin() + long(n));
    }
    if (now - draw_flush_t >= 200) flush_drawing(now);  // like the script: batched every 200 ms
    board.prune(now);
    // textures of text that's gone
    if (!draw_text_cache.empty() && frames % 30 == 0) {
      std::unordered_set<uint32_t> live;
      for (const auto& sh : board.shapes())
        if (sh.kind == drawboard::Kind::Text) live.insert(sh.uuid);
      std::erase_if(draw_text_cache, [&](auto& kv) {
        if (live.count(kv.first)) return false;
        SDL_DestroyTexture(kv.second.tex);
        return true;
      });
    }
  }
  void flush_drawing(double now) {
    draw_flush_t = now;
    if (draw_out.empty()) return;
    const std::string payload = draw_out.take();
    if (client.online()) client.send_custom(R"({"drawboard":")" + drawboard::base64_encode(payload) + "\"}");
  }
  drawboard::Style my_draw_style() const {
    drawboard::Style st;  // the script's defaults: your color, 3 px, 5 s then a 3 s fade
    Rgba c{0, 0, 0, 255};
    if (const Participant* me = client.own()) c = me->color;
    st.r = c.r, st.g = c.g, st.b = c.b;
    return st;
  }
  // Shift+drag draws, Ctrl+drag erases (like the script); runs before the
  // widgets so the press doesn't also play the piano.
  void drawing_input(double now) {
    if (!prefs.drawings || !client.online()) {
      draw_active = false;
      return;
    }
    const SDL_Keymod mods = SDL_GetModState();
    const bool shift = mods & SDL_KMOD_SHIFT, ctrl = mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI);
    const bool inside = in.mx >= 0 && in.my >= 0 && in.mx < float(W) && in.my < float(H);
    const float x = std::clamp(in.mx / float(W), 0.f, 1.f), y = std::clamp(in.my / float(H), 0.f, 1.f);
    if (in.pressed && !in.consumed && top_layer == Base && inside && (shift || ctrl) && !focus) {
      in.consumed = true;  // the stroke owns this press
      draw_active = true;
      draw_chain_started = false;
      draw_lx = x, draw_ly = y;
      draw_move_t = 0;
    }
    if (!draw_active) return;
    if (!in.held || in.released) {
      draw_active = false;
      flush_drawing(now);
      return;
    }
    if (now - draw_move_t < 50 || (x == draw_lx && y == draw_ly)) return;  // the script's 50 ms throttle
    draw_move_t = now;
    if (shift) {
      const drawboard::Style st = my_draw_style();
      const uint32_t id = drawboard::new_uuid();
      drawboard::Shape sh;
      sh.kind = drawboard::Kind::Line;
      sh.style = st;
      sh.pts = {draw_lx, draw_ly, x, y};
      sh.uuid = id;
      sh.owner = client.own_id();
      sh.t0 = now;
      board.add(std::move(sh));
      if (!draw_chain_started) {
        draw_out.start_chain(st, draw_lx, draw_ly, now);
        draw_chain_started = true;
      }
      draw_out.continue_chain(x, y, id, now);
    } else if (ctrl) {
      const float r = 3.f * 8.f / float(std::max(W, H));  // line width x erase factor, like the script
      const auto gone = board.erase(x, y, r, [&](const drawboard::Shape& t, float px, float py, float rr) {
        return text_hit(t, px, py, rr);
      });
      if (!gone.empty()) draw_out.clear_shapes(gone, now);
    }
    draw_lx = x, draw_ly = y;
  }
  // a drawn text's box on screen (the script's erase test: its rotated corners' bounds)
  bool text_hit(const drawboard::Shape& t, float px, float py, float r) {
    const DrawText* dt = draw_text_tex(t);
    if (!dt || t.pts.size() < 2) return false;
    const float sc = std::max(1.f, S(float(t.font_size))) / std::max(1.f, dt->px);
    const float w = float(dt->w) * sc, h = float(dt->h) * sc;
    const int align = t.options & 3;
    const float lx = align == 1 ? -w : align == 2 ? -w / 2 : 0.f;
    const float a = t.rotation * 2 * float(M_PI), ca = std::cos(a), sa = std::sin(a);
    const float ox = t.pts[0] * float(W), oy = t.pts[1] * float(H);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (float cx : {lx, lx + w})
      for (float cy : {-h / 2, h / 2}) {
        const float wx = ox + cx * ca - cy * sa, wy = oy + cx * sa + cy * ca;
        x0 = std::min(x0, wx), x1 = std::max(x1, wx), y0 = std::min(y0, wy), y1 = std::max(y1, wy);
      }
    const float mx = px * float(W), my = py * float(H), rp = r * float(std::max(W, H));
    const float nx = std::clamp(mx, x0, x1) - mx, ny = std::clamp(my, y0, y1) - my;
    return nx * nx + ny * ny <= rp * rp;
  }
  const DrawText* draw_text_tex(const drawboard::Shape& t) {
    auto it = draw_text_cache.find(t.uuid);
    if (it != draw_text_cache.end()) return it->second.tex ? &it->second : nullptr;
    const bool bold = t.options & 0x04, italic = t.options & 0x08;
    const int family = (t.options >> 6) & 3;  // sans, serif, mono, cursive: Noto stands in for all but mono
    Font f = family == 2 ? Font::Mono
             : bold && italic ? Font::BoldItalic
             : bold           ? Font::Bold
             : italic || family == 3 ? Font::Italic
                                     : Font::Normal;
    DrawText dt;
    std::string str = t.text.substr(0, 500);
    dt.tex = text.render_texture(f, str, &dt.w, &dt.h);
    dt.px = text.px_size(f);
    return dt.tex ? &(draw_text_cache[t.uuid] = dt) : (draw_text_cache[t.uuid] = dt, nullptr);
  }
  void draw_drawings(double now) {
    if (!prefs.drawings || board.shapes().empty()) return;
    const float fw = float(W), fh = float(H);
    auto thick_line = [&](float x1, float y1, float x2, float y2, float w, Rgba c) {
      const float dx = x2 - x1, dy = y2 - y1, len = std::sqrt(dx * dx + dy * dy);
      if (len < 0.01f) return;
      const float nx = -dy / len * w / 2, ny = dx / len * w / 2;  // butt ends, like canvas
      batch.tri(x1 + nx, y1 + ny, x2 + nx, y2 + ny, x2 - nx, y2 - ny, c);
      batch.tri(x1 + nx, y1 + ny, x2 - nx, y2 - ny, x1 - nx, y1 - ny, c);
    };
    for (const auto& sh : board.shapes()) {
      const float k = sh.alpha_at(now);
      if (k <= 0) continue;
      if (prefs.hide_bots && sh.bot) continue;
      if (drawing_muted(sh.owner)) continue;
      const Rgba c{sh.style.r, sh.style.g, sh.style.b, uint8_t(std::clamp(sh.style.alpha * k, 0.f, 1.f) * 255.f)};
      if (c.a == 0) continue;
      const auto& p = sh.pts;
      const float lw = std::max(1.f, S(float(sh.style.width)));
      switch (sh.kind) {
        case drawboard::Kind::Line:
          if (p.size() >= 4) thick_line(p[0] * fw, p[1] * fh, p[2] * fw, p[3] * fh, lw, c);
          break;
        case drawboard::Kind::Triangle:
          if (p.size() >= 6) batch.tri(p[0] * fw, p[1] * fh, p[2] * fw, p[3] * fh, p[4] * fw, p[5] * fh, c);
          break;
        case drawboard::Kind::Ellipse: {
          if (p.size() < 4) break;
          const float cx = p[0] * fw, cy = p[1] * fh, rx = p[2] * fw, ry = p[3] * fh;
          const int seg = std::clamp(int((rx + ry) / 3), 16, 96);
          for (int i = 0; i < seg; i++) {
            const float a0 = 2 * float(M_PI) * i / seg, a1 = 2 * float(M_PI) * (i + 1) / seg;
            const float x0 = cx + rx * std::cos(a0), y0 = cy + ry * std::sin(a0);
            const float x1 = cx + rx * std::cos(a1), y1 = cy + ry * std::sin(a1);
            if (sh.fill) batch.tri(cx, cy, x0, y0, x1, y1, c);
            else thick_line(x0, y0, x1, y1, lw, c);
          }
          break;
        }
        case drawboard::Kind::Polygon: {
          const size_t n = p.size() / 2;
          if (n < 2) break;
          if (sh.fill) {
            for (size_t j = 1; j + 1 < n; j++)  // a fan, like the script's hit test
              batch.tri(p[0] * fw, p[1] * fh, p[2 * j] * fw, p[2 * j + 1] * fh, p[2 * j + 2] * fw, p[2 * j + 3] * fh, c);
          } else {
            for (size_t j = 0; j < n; j++) {
              const size_t q = (j + 1) % n;
              thick_line(p[2 * j] * fw, p[2 * j + 1] * fh, p[2 * q] * fw, p[2 * q + 1] * fh, lw, c);
            }
          }
          break;
        }
        case drawboard::Kind::Text: {
          if (p.size() < 2) break;
          const DrawText* dt = draw_text_tex(sh);
          if (!dt) break;
          batch.flush(ren);
          const float sc = std::max(1.f, S(float(sh.font_size))) / std::max(1.f, dt->px);
          const float w = float(dt->w) * sc, h = float(dt->h) * sc;
          const int align = sh.options & 3;
          const float lx = align == 1 ? -w : align == 2 ? -w / 2 : 0.f;  // left / right / center
          const float ox = p[0] * fw, oy = p[1] * fh;
          const double deg = double(sh.rotation) * 360.0;
          const SDL_FRect dst{ox + lx, oy - h / 2, w, h};
          const SDL_FPoint pivot{-lx, h / 2};
          SDL_SetTextureColorMod(dt->tex, c.r, c.g, c.b);
          SDL_SetTextureAlphaMod(dt->tex, c.a);
          SDL_RenderTextureRotated(ren, dt->tex, nullptr, &dst, deg, &pivot, SDL_FLIP_NONE);
          // underline / line-through, turned with the text
          const float a = float(deg * M_PI / 180), ca = std::cos(a), sa = std::sin(a);
          auto local = [&](float u, float v, float& X, float& Y) { X = ox + u * ca - v * sa, Y = oy + u * sa + v * ca; };
          const float th = std::max(1.f, std::floor(S(float(sh.font_size)) / 12));
          for (int deco = 0; deco < 2; deco++) {
            if (!(sh.options & (deco ? 0x20 : 0x10))) continue;
            const float v = deco ? 0.f : h / 2 - th;
            float X1, Y1, X2, Y2;
            local(lx, v, X1, Y1);
            local(lx + w, v, X2, Y2);
            thick_line(X1, Y1, X2, Y2, th, c);
          }
          break;
        }
      }
    }
    batch.flush(ren);
  }

  // ask participants we don't know about, a few per second (custom has a byte quota)
  void hat_tick(double now) {
    if (!hats_on() || !client.online()) return;
    client.subscribe_custom(true);
    hat_budget = std::min(10.0, hat_budget + (now - hat_budget_t) / 100.0);  // 10 per second
    hat_budget_t = now;
    for (auto& up : client.participants()) {
      if (hat_budget < 1) break;
      const Participant& p = *up;
      if (p.id == client.own_id() || part_hats.count(p.id)) continue;
      auto q = hat_queried.find(p.id);
      if (q != hat_queried.end() && now - q->second < 60000) continue;  // asked recently; maybe no script
      hat_queried[p.id] = now;
      hat_budget -= 1;
      client.send_custom(R"({"m":"hat_query"})", p.id);
    }
  }
  void on_custom(const std::string& from, const std::string& json) {
    if (json.find("\"drawboard\"") != std::string::npos) {  // the drawing script's
      on_drawboard(from, json);
      return;
    }
    // "p" is the sender's participant id on MPP.net but its user _id on
    // mpp-server-dev2 (which also echoes our own sends back): hats are kept by
    // participant id. Replies go to `from` as given, which both servers route.
    if (!hats_on() || from.empty() || is_me(from)) return;
    const Participant* sender = find_any(from);
    const std::string key = sender ? sender->id : from;
    simdjson::dom::parser jp;
    simdjson::dom::object o;
    if (jp.parse(json).get(o)) return;
    std::string_view m;
    if (o["m"].get_string().get(m) && o["evtn"].get_string().get(m)) return;
    if (m.starts_with("hat_")) m.remove_prefix(4);
    if (m == "query") {
      if (!my_hat.empty()) client.send_custom(R"({"m":"hat_query_reply","hat":")" + my_hat + "\"}", from);
    } else if (m == "query_reply" || m == "change") {
      std::string_view h;
      if (o["hat"].get_string().get(h)) return;
      if (valid_hat_id(h)) part_hats[key] = std::string(h);
      else part_hats.erase(key);  // "" or junk: no hat
    }
  }

  void load_site_images() {
    std::string dir = !opt.site_assets.empty() ? opt.site_assets : cfg.get("site_assets");
    if (dir.empty() && kWeb) dir = "/assets/site";
    if (dir.empty()) {
      const char* home = std::getenv("HOME");
      if (home) dir = std::string(home) + "/source/repos/frontend/client";
    }
    site_dir = dir;
    img_crown = load_site_img("crown.png");
    img_cursor = load_site_img("cursor.png");
    img_arrow = load_site_img("arrow.png");
    img_volume = load_site_img("volume2.png");
    img_nochat = load_site_img("no-chat.png");
    img_crownsolo = load_site_img("crownsolo.png");
    int n = !!img_crown + !!img_cursor + !!img_arrow + !!img_volume + !!img_nochat + !!img_crownsolo;
    if (n) SDL_Log("site images: %d/6 loaded from %s", n, site_dir.c_str());
  }
  void free_site_images() {
    for (SiteImg* im : {&img_crown, &img_cursor, &img_arrow, &img_volume, &img_nochat, &img_crownsolo})
      if (im->t) SDL_DestroyTexture(im->t), *im = {};
  }
  // draw an image at its natural size times `scale` (S() applied), top-left at x, y
  // Pixel art stays crisp: whole-pixel position, a whole-number zoom where
  // possible (nearest sampling), else pixel-art filtering.
  SDL_FRect crisp_rect(float x, float y, float w, float h, float sw, float sh, SDL_Texture* t) {
    const float zoom = w / sw;
    const float iz = std::max(1.f, std::round(zoom));
    const bool whole = std::fabs(zoom - iz) < 0.2f;
    if (whole) w = sw * iz, h = sh * iz;
    SDL_SetTextureScaleMode(t, whole ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_PIXELART);
    return {std::round(x), std::round(y), std::round(w), std::round(h)};
  }
  void blit(const SiteImg& im, float x, float y, float scale = 1, float alpha = 1, const SDL_FRect* src = nullptr,
            double angle = 0, SDL_FlipMode flip = SDL_FLIP_NONE) {
    batch.flush(ren);
    const float sw = src ? src->w : im.w, sh = src ? src->h : im.h;
    const SDL_FRect d = crisp_rect(x, y, S(sw * scale), S(sh * scale), sw, sh, im.t);
    SDL_SetTextureAlphaModFloat(im.t, alpha);
    if (angle != 0 || flip != SDL_FLIP_NONE) SDL_RenderTextureRotated(ren, im.t, src, &d, angle, nullptr, flip);
    else SDL_RenderTexture(ren, im.t, src, &d);
  }
  // crown: the site's image where available, else the drawn shape. (x, y) is
  // the image's top-left; it is 16 px with the crown in rows 3..12.
  void draw_crown(float x, float y, float scale = 1, float alpha = 1) {
    if (img_crown) blit(img_crown, x, y, scale, alpha);
    else draw_crown_shape(x + S(1) * scale, y + S(5) * scale, S(14) * scale, {0xff, 0xd7, 0x00, uint8_t(255 * alpha)});
  }

  void draw_crown_shape(float x, float y, float size, Rgba c) {
    const float w = size, h = size * 0.7f;
    batch.rect(x, y + h * 0.55f, w, h * 0.45f, c);
    batch.tri(x, y + h * 0.55f, x + w * 0.2f, y + h * 0.55f, x, y, c);
    batch.tri(x + w * 0.3f, y + h * 0.55f, x + w * 0.7f, y + h * 0.55f, x + w * 0.5f, y - h * 0.1f, c);
    batch.tri(x + w * 0.8f, y + h * 0.55f, x + w, y + h * 0.55f, x + w, y, c);
  }

  void draw_cursors() {
    if (prefs.hide_cursors) return;
    const auto ppl = shown_participants();
    // pass 1: arrows + label backgrounds; pass 2: names
    struct Label {
      float x, y;
      const Participant* p;
      float a;
    };
    std::vector<Label> labels;
    labels.reserve(ppl.size());
    struct Crowned {
      float x, y, size, a;
    };
    std::vector<Crowned> crowned;  // like the site: the crown after the cursor's name
    struct Hatted {
      const SiteImg* img;
      float x, y, size, a;
    };
    std::vector<Hatted> hatted;  // hats: after the name (or beside the crown), like the hats script
    struct Tagged {
      const Participant* p;
      float x, y;  // where the tag's text goes
      float a;
    };
    std::vector<Tagged> tagged;  // like the site's .curtag: the tag badge before the name
    for (const Shown& sh : ppl) {
      const Participant& p = *sh.p;
      const float fa = sh.a;  // joining / leaving fade
      if (fa <= 0) continue;
      auto A = [fa](Rgba c) {
        c.a = uint8_t(float(c.a) * fa);
        return c;
      };
      if (!show_own_cursor && p.id == client.own_id()) continue;
      if (prefs.hide_bots && is_bot(p)) continue;
      // your own cursor moves as sent (rate-limited like the server), smoothed
      // like everyone else's: what the others see
      const float x = p.dx / 100.f * float(W), y = p.dy / 100.f * float(H);
      if (x < -S(50) || y < -S(50) || x > float(W) + S(10) || y > float(H) + S(10)) continue;
      // classic pointer, ~22 px: head triangle + tail quad, black outline via offset passes
      const float u = S(1.15f);
      auto arrow = [&](float ox, float oy, Rgba c) {
        const float X = x + ox, Y = y + oy;
        batch.tri(X, Y, X, Y + 16 * u, X + 11.5f * u, Y + 11.5f * u, c);
        batch.tri(X + 3.6f * u, Y + 12 * u, X + 6.6f * u, Y + 19 * u, X + 9.2f * u, Y + 18 * u, c);
        batch.tri(X + 3.6f * u, Y + 12 * u, X + 9.2f * u, Y + 18 * u, X + 6.4f * u, Y + 11.2f * u, c);
      };
      if (img_cursor) {
        // the site's pointer: the image's tip is ~2 px in from its corner
        blit(img_cursor, x - S(2) * 1.15f, y - S(2) * 1.15f, 1.15f, fa);
      } else {
        const float o = std::max(1.f, S(1.2f));
        const Rgba outline = A({0, 0, 0, 200});
        arrow(-o, 0, outline);
        arrow(o, 0, outline);
        arrow(0, -o, outline);
        arrow(0, o, outline);
        arrow(0, 0, A(p.color));
      }
      auto sz = text.measure(Font::Normal, p.name);
      const float lx = x + S(10), ly = y + S(24);
      const float box_h = sz.h + S(2);
      // Like the site's `.cursor.owner .name:after { content: url(crown.png); top: -8px }`:
      // the crown is inline after the name, inside the label (which widens for
      // it), raised 8 px so it straddles the label's top edge: of the 16 px
      // image (crown drawn in rows 3..12), the top 7 px stick out above. Here
      // the size and offset follow the label's real height (font, UI scale).
      const bool has_crown = !sh.ghost && client.channel().crown.present && client.channel().crown.participant_id == p.id;
      const float cs = has_crown ? std::round(box_h * 16.f / 17.f) : 0.f;
      const float gap = has_crown ? S(2) : 0.f;
      // Hats, placed like the hats script (measured in the browser with the site's
      // CSS: a 16 px hat on an 18 px label, scaled with the label here):
      //  - normally right after the name: the label widens by the hat, whose right
      //    edge is flush with the label's and whose top is 6 px above the label's;
      //  - with the crown, 17 px in from the label's right edge, 6 px up (over the
      //    end of the name, beside the crown), and the label doesn't widen.
      const SiteImg* hat = hat_of(sh);
      const float hs = hat ? std::round(box_h * 16.f / 18.f) : 0.f;
      const float hat_w = hat && !has_crown ? hs - S(5) : 0.f;  // the hat replaces the right padding
      // Tag: like the site's .curtag, a rounded badge in the tag's color at the
      // label's start (1 px in, 4 px padding, 5 px before the name), nearly as
      // tall as the label.
      float tag_w = 0;
      Text::Size tts{};
      if (p.has_tag && !p.tag_text.empty()) {
        tts = text.measure(Font::Small, p.tag_text);
        tag_w = tts.w + S(8);
      }
      const float name_x = tag_w > 0 ? lx + S(2) + tag_w + S(5) : lx + S(5);
      const float label_w = (name_x - lx) + sz.w + S(5) + gap + cs + hat_w;
      batch.rrect({lx, ly, label_w, box_h}, S(3), A(p.color));
      if (tag_w > 0) {
        const float th = box_h - S(2);
        batch.rrect({lx + S(2), ly + S(1), tag_w, th}, std::min(S(5), th / 2), A(p.tag_color));
        tagged.push_back({&p, lx + S(2) + S(4), ly + S(1) + (th - tts.h) / 2, fa});
      }
      labels.push_back({name_x, ly + S(1), &p, fa});
      if (has_crown) crowned.push_back({name_x + sz.w + gap, ly - std::round(cs * 7.f / 16.f), cs, fa});
      if (hat) {
        if (has_crown) hatted.push_back({hat, lx + label_w - std::round(hs * 17.f / 16.f) - hs, ly - std::round(hs * 6.f / 16.f), hs, fa});
        else hatted.push_back({hat, name_x + sz.w, ly - std::round(hs * 6.f / 16.f), hs, fa});
      }
    }
    batch.flush(ren);
    for (auto& t : tagged) text.draw(Font::Small, t.p->tag_text, t.x, t.y, Rgba{255, 255, 255, uint8_t(255 * t.a)});
    for (auto& l : labels)
      text.draw(Font::Normal, l.p->name, l.x, l.y, Rgba{255, 255, 255, uint8_t(255 * l.a)});
    for (const auto& c : crowned) draw_crown(c.x, c.y, c.size / S(16), c.a);
    for (const auto& h : hatted) blit(*h.img, h.x, h.y, h.size / S(16), h.a);
    batch.flush(ren);
  }

  // The site's dropped crown: shown when nobody holds it (or its holder left),
  // it slides from start to end over 2 s spinning once a second, then shows how
  // long until anyone may take it (15 s after the drop). Click to claim.
  // Like the site's #crown: 16 px, its top-left corner at the position, above
  // the bottom bar and cursors. Called twice a frame: first (draw=false) to take
  // its click before the widgets under it, then late to draw it on top.
  void draw_dropped_crown(double now, bool draw) {
    const Crown& cr = client.channel().crown;
    if (!client.online() || !cr.present) return;
    if (!cr.participant_id.empty() && client.find(cr.participant_id)) return;  // someone here has it
    const double since = now - client.server_to_local(cr.time);
    const float t = float(std::clamp(since / 2000.0, 0.0, 1.0));  // linear, like the site
    const float x = (cr.start_x + (cr.end_x - cr.start_x) * t) / 100.f * float(W);
    const float y = (cr.start_y + (cr.end_y - cr.start_y) * t) / 100.f * float(H);
    const float size = S(16);
    FRect r{x, y, size, size};
    if (!draw) {
      if (hit(r, Base)) want_hand = true;
      if (clicked(r, Base)) client.give_crown(client.own_id());
      return;
    }
    const bool falling = since >= 0 && since < 2000 && !prefs.reduce_motion;
    if (img_crown) {
      batch.flush(ren);
      const double ang = falling ? std::fmod(since / 1000.0, 1.0) * 360.0 : 0.0;
      blit(img_crown, r.x, r.y, size / S(16), 1.f, nullptr, ang);
    } else {
      draw_crown_shape(r.x, r.y + S(3), size, {0xff, 0xd7, 0x00, 255});
    }
    if (since >= 2000 && since < 15000) {  // the countdown, small, right after the crown
      char b[16];
      std::snprintf(b, sizeof b, "%ds", int(std::ceil((15000 - since) / 1000)));
      const float ty = r.y + (size - text.line_height(Font::Small)) / 2;
      text.draw(Font::Small, b, r.x + size + S(1), ty, kWhite);
    }
    batch.flush(ren);
  }


  // Top right: the version, and a few live facts to fill the corner.
  float corner_w = 0, corner_h = 0;  // its size last frame (the names wrap before it)
  void draw_corner_info() {
#ifndef VIBEMPP_VERSION
#define VIBEMPP_VERSION "dev"
#endif
    struct Line {
      std::string t;
      Rgba c;
      Rgba dot{0, 0, 0, 0};
    };
    std::vector<Line> lines;
    const Rgba dim{0xff, 0xff, 0xff, 150}, faint{0xff, 0xff, 0xff, 110};
    lines.push_back({"vibempp " VIBEMPP_VERSION, {0xff, 0xff, 0xff, 190}});
    using St = MppClient::Status;
    switch (client.status()) {
      case St::Connected: {
        const int ping = int(std::lround(client.ping_ms()));
        lines.push_back({ping > 0 ? "Connected · " + std::to_string(ping) + " ms" : "Connected", dim, {0x4c, 0xd9, 0x64, 230}});
        break;
      }
      case St::Connecting:
      case St::Joining: lines.push_back({"Connecting…", dim, {0xff, 0xc1, 0x45, 230}}); break;
      default: lines.push_back({"Offline", dim, {0x99, 0x99, 0x99, 200}}); break;
    }
    if (client.online()) {
      const size_t n = client.participants().size();
      std::string room = client.channel().id.empty() ? "?" : client.channel().id;
      if (text.measure(Font::Small, room).w > S(160)) {  // long room names: cut, keep it a corner
        while (!room.empty() && text.measure(Font::Small, room + "…").w > S(160)) {
          do room.pop_back();
          while (!room.empty() && (static_cast<unsigned char>(room.back()) & 0xC0) == 0x80);
          if (!room.empty()) room.pop_back();
        }
        room += "…";
      }
      lines.push_back({room + " · " + std::to_string(n) + (n == 1 ? " player" : " players"), faint});
      if (notes_ps >= 0.5) lines.push_back({"♪ " + std::to_string(int(std::lround(notes_ps))) + " notes/s", faint});
    }
    const float lh = text.line_height(Font::Small), dot = S(6);
    float w = 0;
    for (const auto& l : lines) w = std::max(w, text.measure(Font::Small, l.t).w + (l.dot.a ? dot + S(5) : 0));
    const float right = float(W) - S(10);
    float y = S(6);
    for (const auto& l : lines) {
      const float tw = text.measure(Font::Small, l.t).w;
      float x = right - tw;
      if (l.dot.a) {
        batch.rrect({x - dot - S(5), y + (lh - dot) / 2, dot, dot}, dot / 2, l.dot);
        batch.flush(ren);
      }
      text.draw(Font::Small, l.t, x, y, l.c);
      y += lh;
    }
    corner_w = w + S(10);
    corner_h = y;
    anchors["status"] = {right - w, S(6), w, y - S(6)};  // notifications aimed at the status point here
  }

  void draw_names() {
    float x = S(8), y = S(6);  // like the site: 6 px from the top
    const float hgt = text.line_height(Font::Bold) + S(6);
    const auto& cr = client.channel().crown;
    struct Item {
      FRect r;
      const Participant* p;
      float a;
      bool ghost;
      const SiteImg* hat;
    };
    std::vector<Item> items;
    for (const Shown& sh : shown_participants()) {
      const Participant& p = *sh.p;
      if (sh.a <= 0) continue;
      if (prefs.hide_bots && is_bot(p) && p.id != client.own_id()) continue;
      const bool crown = cr.present && cr.participant_id == p.id;
      float w = text.measure(Font::Normal, p.name.empty() ? "?" : p.name).w + S(14);
      float tagw = 0;
      if (p.has_tag) tagw = text.measure(Font::Small, p.tag_text).w + S(8);
      if (p.vanished) tagw += text.measure(Font::Small, "VANISH").w + S(8) + (tagw ? S(4) : 0);
      (void)crown;
      w += tagw ? tagw + S(4) : 0;
      // rows beside the corner info stop short of it
      const float lim = y < corner_h ? float(W) - corner_w - S(16) : float(W) - S(8);
      if (x + w > lim && x > S(8)) {
        x = S(8);
        y += hgt + S(12);  // room for the crown above the next row
      }
      // the badge hops when its owner plays a note (like the site)
      const uint32_t src = p.id == client.own_id() ? kOwnSrc : src_hash(p.id);
      float hop = 0;
      if (auto b = bounce_at.find(src); b != bounce_at.end() && !prefs.reduce_motion) {
        // a pop: up in 50 ms (ease-out), back down over 350 ms (ease-in-out)
        const double dt = now_ms - b->second;
        constexpr double kUp = 50, kDown = 350;
        if (dt >= 0 && dt < kUp) {
          const float t = float(dt / kUp);
          hop = S(6) * (1 - (1 - t) * (1 - t));
        } else if (dt >= kUp && dt < kUp + kDown) {
          const float t = float((dt - kUp) / kDown);
          hop = S(6) * (1 - t * t * (3 - 2 * t));
        }
      }
      items.push_back({{x, y - hop, w, hgt}, &p, sh.a, sh.ghost != nullptr, hat_of(sh)});
      x += w + S(5);
    }
    if (!items.empty()) {
      FRect nb = items.front().r;
      for (auto& it : items) {
        const float r2 = std::max(nb.x + nb.w, it.r.x + it.r.w), b2 = std::max(nb.y + nb.h, it.r.y + it.r.h);
        nb.x = std::min(nb.x, it.r.x);
        nb.y = std::min(nb.y, it.r.y);
        nb.w = r2 - nb.x;
        nb.h = b2 - nb.y;
      }
      anchors["names"] = nb;
    }
    for (auto& it : items) batch.rrect(it.r, S(3), Rgba{it.p->color.r, it.p->color.g, it.p->color.b, uint8_t(it.p->color.a * it.a)});
    batch.flush(ren);
    for (auto& it : items) {
      const Participant& p = *it.p;
      auto A = [&](Rgba c) {
        c.a = uint8_t(float(c.a) * it.a);
        return c;
      };
      float tx = it.r.x + S(7);
      auto tag = [&](std::string_view t, Rgba bg, Rgba fg) {
        auto ts = text.measure(Font::Small, t);
        batch.rrect({tx, it.r.y + (it.r.h - ts.h - S(2)) / 2, ts.w + S(8), ts.h + S(2)}, S(2), A(bg));
        batch.flush(ren);
        text.draw(Font::Small, t, tx + S(4), it.r.y + (it.r.h - ts.h) / 2, A(fg));
        tx += ts.w + S(12);
      };
      if (p.has_tag) tag(p.tag_text, p.tag_color, kWhite);
      if (p.vanished) tag("VANISH", {0x00, 0xff, 0xcc, 255}, kBlack);
      const bool crowned = !it.ghost && cr.present && cr.participant_id == p.id;
      if (crowned) {  // the crown sits on top of the badge
        draw_crown(it.r.x + S(4), it.r.y - S(6), 1, it.a);  // resting on the top edge of the badge
        batch.flush(ren);
      }
      if (const SiteImg* h = it.hat) {  // like the hats script: 16 px, top -8, left 4 (20 beside a crown)
        batch.flush(ren);
        blit(*h, it.r.x + S(crowned ? 20 : 4), it.r.y - S(8), 1, it.a);
      }
      // like the site: white names whatever the badge color (the text shadow keeps
      // them readable); red when muted
      const Rgba tc = A((p.muted_notes || p.muted_chat) ? Rgba{0xff, 0x4a, 0x4a, 255} : kWhite);
      const auto ns = text.draw(Font::Normal, p.name.empty() ? "?" : p.name, tx, it.r.y + S(3), tc);
      (void)ns;
      if (!it.ghost && p.id == client.own_id()) {  // like the site: a small "Me" centered on the badge's top edge
        const auto ms = text.measure(Font::Small, "Me");
        const float mx = std::round(it.r.x + (it.r.w - ms.w) / 2), my = std::max(0.f, std::round(it.r.y - ms.h * 0.6f));
        text.draw(Font::Small, "Me", mx, my, A(kWhite));
      }
      if (!it.ghost && clicked(it.r, Base)) {
        if (p.id == client.own_id()) {
          open_modal(Modal::UserSettings);  // like the site: your own name opens the name/color dialog
        } else {
          menu_participant = p.id;
          menu_anchor = it.r;
        }
      }
    }
  }

  void draw_participant_menu() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    if (menu_participant.empty()) return;
    Participant* p = client.find_mut(menu_participant);
    if (!p) {
      menu_participant.clear();
      return;
    }
    const bool own = p->id == client.own_id();
    const bool owner = client.is_owner();
    std::vector<std::pair<std::string, int>> items;  // label, action
    if (!own) {
      items.push_back({p->muted_notes ? "Unmute notes" : "Mute notes", 1});
      items.push_back({p->muted_chat ? "Unmute chat" : "Mute chat", 2});
      items.push_back({"Send DM", 3});
      if (prefs.drawings) items.push_back({drawing_muted(p->id) ? "Show drawings" : "Hide drawings", 20});
      // staff / owner items, shown like the site only with the right to use them
      if (owner || client.has_permission("chownAnywhere")) {
        if (!client.channel().settings.lobby) items.push_back({"Give crown", 4});
        items.push_back({"Kickban...", 5});
      }
      if (client.has_permission("siteBan")) items.push_back({"Site ban...", 8});
      if (client.has_permission("usersetOthers")) {
        items.push_back({"Set color...", 9});
        items.push_back({"Set name...", 10});
      }
    } else {
      items.push_back({"Change name & color...", 6});
    }
    // dark popup: header (color dot, name, id) then flat rows
    const float pad = S(6), rh = S(24);
    const float name_h = text.line_height(Font::Bold), id_h = text.line_height(Font::Small);
    const std::string& uid = p->user_id.empty() ? p->id : p->user_id;  // shown in full
    const bool two_ids = !p->user_id.empty() && p->user_id != p->id;  // servers with session ids
    const float head_h = pad + name_h + id_h * (two_ids ? 2 : 1) + pad;
    const float copied_w = text.measure(Font::Small, "  copied ✓").w;
    float bw = std::max(S(160), std::max(text.measure(Font::Normal, p->name).w + S(18),
                                         text.measure(Font::Small, uid).w + copied_w));
    bw = std::min(bw, std::max(S(280), text.measure(Font::Small, uid).w + copied_w));
    FRect box{menu_anchor.x, menu_anchor.y + menu_anchor.h + S(4) - (1 - appear(menu_open_t)) * S(10), bw + 2 * pad,
              head_h + float(items.size()) * rh + S(4)};
    box.x = std::clamp(box.x, S(4), std::max(S(4), float(W) - box.w - S(4)));
    batch.rrect({box.x + S(2), box.y + S(4), box.w, box.h}, S(8), {0, 0, 0, 70});  // shadow
    batch.rrect(box, S(8), ui(Rgba{0x1c, 0x1c, 0x1c, 245}));
    batch.rring(box, S(8), std::max(1.f, S(1)), ui(Rgba{0x44, 0x44, 0x44, 255}));
    const Rgba pc = hex_or(p->color_hex, ui(Rgba{0x77, 0x77, 0x77, 255}));
    batch.rrect({box.x + pad, box.y + pad + (name_h - S(10)) / 2, S(10), S(10)}, S(5), pc);
    batch.rect(box.x + S(1), box.y + head_h - S(1), box.w - S(2), std::max(1.f, S(1)), ui(Rgba{0x3a, 0x3a, 0x3a, 255}));
    batch.flush(ren);
    SDL_Rect hclip{int(box.x), int(box.y), int(box.w - pad), int(head_h)};
    SDL_SetRenderClipRect(ren, &hclip);
    text.draw(Font::Normal, p->name, box.x + pad + S(16), box.y + pad, ui(kWhite));
    // the id: click to copy
    const auto us = text.measure(Font::Small, uid);
    FRect idr{box.x + pad - S(2), box.y + pad + name_h, us.w + S(4), id_h};
    const bool idh = hit(idr, Popup);
    text.draw(Font::Small, uid, box.x + pad, box.y + pad + name_h, idh ? ui(kWhite) : ui(Rgba{0x99, 0x99, 0x99, 255}));
    if (idh) {
      batch.rect(box.x + pad, idr.y + id_h * 0.9f, us.w, std::max(1.f, S(1)), ui(kWhite));
      batch.flush(ren);
      want_hand = true;
    }
    if (now_ms - id_copied_t < 1500 && id_copied == uid)
      text.draw(Font::Small, "  copied ✓", box.x + pad + us.w, idr.y, {0x8f, 0xd0, 0x8f, 255});
    if (two_ids) {  // the participant (session) id as well, also click to copy
      const std::string sl = "id " + p->id;
      const auto ss = text.measure(Font::Small, sl);
      FRect sr{box.x + pad - S(2), idr.y + id_h, ss.w + S(4), id_h};
      const bool sh = hit(sr, Popup);
      text.draw(Font::Small, sl, box.x + pad, sr.y, sh ? ui(kWhite) : ui(Rgba{0x77, 0x77, 0x77, 255}));
      if (sh) want_hand = true;
      if (now_ms - id_copied_t < 1500 && id_copied == p->id)
        text.draw(Font::Small, "  copied ✓", box.x + pad + ss.w, sr.y, {0x8f, 0xd0, 0x8f, 255});
      if (clicked(sr, Popup)) {
        set_clipboard(p->id);
        id_copied = p->id;
        id_copied_t = now_ms;
      }
    }
    SDL_SetRenderClipRect(ren, nullptr);
    if (clicked(idr, Popup)) {
      set_clipboard(uid);
      id_copied = uid;
      id_copied_t = now_ms;
    }
    float y = box.y + head_h + S(2);
    for (auto& [label, act] : items) {
      FRect row{box.x + S(2), y, box.w - S(4), rh};
      if (const float hk = hover_k(row, hit(row, Popup), 3); hk > 0) {
        batch.rrect(row, S(2), fade_in(acc_dim(0.45f), hk));
        batch.flush(ren);
      }
      text.draw(Font::Normal, label, row.x + pad, row.y + (rh - text.line_height(Font::Normal)) / 2,
                act == 5 ? Rgba{0xff, 0x8a, 0x80, 255} : ui(kWhite));
      if (clicked(row, Popup)) {
        switch (act) {
          case 1: p->muted_notes = !p->muted_notes; break;
          case 20: set_drawing_muted(*p, !drawing_muted(p->id)); break;
          case 2: p->muted_chat = !p->muted_chat; break;
          case 3:
            dm_target = p->user_id.empty() ? p->id : p->user_id;
            dm_target_name = p->name;
            set_focus(&chat_input);
            break;
          case 4: {
            const std::string pid = p->id;
            ask("Give crown", "Give room ownership to " + p->name + "?", nullptr,
                [this, pid](const std::string&) { client.give_crown(pid); });
            break;
          }
          case 5: {
            const std::string target = uid;
            ask("Kickban " + p->name, "How many minutes? (0-300)", "30", [this, target](const std::string& v) {
              char* end = nullptr;
              double m = std::strtod(v.c_str(), &end);
              if (end == v.c_str() || !std::isfinite(m)) m = 0;
              client.kickban(target, int64_t(m * 60 * 1000));
            });
            break;
          }
          case 6: open_modal(Modal::UserSettings); break;
          case 8:
            open_modal(Modal::SiteBan);
            f_ban_id = uid;
            break;
          case 9: {
            const std::string target = uid;
            ask("Set color of " + p->name, "What color?", p->color_hex.c_str(),
                [this, target](const std::string& v) { client.set_other_color(target, v); });
            break;
          }
          case 10: {
            const std::string target = uid;
            ask("Set name of " + p->name, "What name?", p->name.c_str(),
                [this, target](const std::string& v) { client.set_other_name(target, v); });
            break;
          }
        }
        menu_participant.clear();
        return;
      }
      y += rh;
    }
    if (in.pressed && !box.contains(in.mx, in.my) && !in.consumed) {
      menu_participant.clear();
      in.consumed = true;
    }
  }

  // chat panel bottom-left, above the bottom bar
  // Participant for a mention id (participant id or user _id).
  const Participant* find_any(std::string_view id) const {
    if (const Participant* p = client.find(id)) return p;
    for (auto& up : client.participants())
      if (up->user_id == id) return up.get();
    return nullptr;
  }
  bool is_me(std::string_view id) const {
    const Participant* me = client.own();
    return !id.empty() && (id == client.own_id() || (me && id == me->user_id));
  }

  const std::vector<chatfmt::Span>& formatted(const ChatLine& l) {
    auto it = fmt_cache.find(l.seq);
    if (it != fmt_cache.end()) return it->second;
    if (fmt_cache.size() > 2 * MppClient::kMaxChat) {  // drop lines that left the history
      const uint64_t oldest = client.chat().empty() ? 0 : client.chat().front().seq;
      std::erase_if(fmt_cache, [&](const auto& kv) { return kv.first < oldest; });
    }
    std::vector<chatfmt::Span> spans;
    if (l.system) spans.push_back({l.text, 0, -1, {}});
    else spans = chatfmt::parse(l.text, [this](std::string_view id) { return find_any(id) != nullptr; });
    return fmt_cache.emplace(l.seq, std::move(spans)).first->second;
  }

  // Lays out (and with draw=true, draws) one message body; returns its size.
  // Handles links, spoilers and mentions, including hover and clicks.
  Text::Size chat_body(const ChatLine& l, float x, float y, int wrap, float fade, bool draw, bool shadow) {
    const auto& spans = formatted(l);
    std::vector<std::string> owned(spans.size());
    std::vector<Text::RichSpan> rs(spans.size());
    for (size_t i = 0; i < spans.size(); i++) {
      const chatfmt::Span& sp = spans[i];
      std::string_view t = sp.text;
      float pad = 0;
      if (sp.style & chatfmt::kMention) {
        if (const Participant* p = find_any(sp.ref)) {
          owned[i] = is_me(p->id) ? p->name : "@" + p->name;  // like the site: your own mention is a pill
          t = owned[i];
          if (is_me(p->id)) pad = std::round(S(5));  // the pill's padding (3) + a gap (2), like the site's
        }
      }
      Font f = Font::Normal;
      if (sp.style & chatfmt::kCode) f = Font::Mono;
      else if ((sp.style & chatfmt::kBold) && (sp.style & chatfmt::kItalic)) f = Font::BoldItalic;
      else if (sp.style & (chatfmt::kBold | chatfmt::kMention)) f = Font::Bold;
      else if (sp.style & chatfmt::kItalic) f = Font::Italic;
      rs[i] = {t, f, pad};
    }
    Text::Size sz;
    const auto& pieces = text.rich(rs, wrap, &sz);
    if (!draw) return sz;
    auto alpha = [&](Rgba c) {
      c.a = uint8_t(float(c.a) * fade);
      return c;
    };
    // like the site: message text in the sender's color (the shadow keeps dark ones readable)
    Rgba base = l.system ? Rgba{0xcc, 0xcc, 0xcc, 255} : kWhite;
    if (!l.system && prefs.chat_text_color && !prefs.chat_no_colors) base = l.author_color;  // DMs too, like the site
    const float line = std::max(1.f, S(1));
    // a spoiler is open while hovered or after a click
    auto spoiler_hovered = [&](int sid) {
      for (const auto& pc : pieces)
        if (pc.span >= 0 && spans[size_t(pc.span)].spoiler == sid &&
            FRect{x + pc.x, y + pc.y, pc.w, pc.h}.contains(in.mx, in.my))
          return true;
      return false;
    };
    for (const auto& pc : pieces) {
      if (pc.span < 0) continue;
      const chatfmt::Span& sp = spans[size_t(pc.span)];
      FRect r{x + pc.x, y + pc.y, pc.w, pc.h};
      Rgba c = base;
      Rgba bg{0, 0, 0, 0};
      bool underline = sp.style & chatfmt::kUnderline;
      const bool hov = !shadow && r.contains(in.mx, in.my) && top_layer == Base;
      if (sp.style & chatfmt::kCode) {
        c = {0xe8, 0xe8, 0xe8, 255};
        bg = {0xff, 0xff, 0xff, 34};
      }
      if (sp.style & chatfmt::kLink) {
        c = hov ? Rgba{0xee, 0x00, 0x55, 255} : Rgba{0xff, 0x44, 0x66, 255};
        underline |= hov;
        if (hov) want_hand = true;
        if (hov && in.pressed && !in.consumed) {
          in.consumed = true;
          SDL_OpenURL(sp.ref.c_str());
        }
      }
      if (sp.style & chatfmt::kMention) {
        if (const Participant* p = find_any(sp.ref)) {
          if (is_me(p->id)) {
            bg = p->color;
            c = luminance(p->color) > 0.6f ? kBlack : kWhite;
          } else {
            c = p->color;
          }
        }
      }
      if (sp.style & chatfmt::kSpoiler) {
        const auto key = std::make_pair(l.seq, sp.spoiler);
        const bool open = spoilers_open.count(key) || spoiler_hovered(sp.spoiler);
        // fade between the covered box and the revealed text
        float k = 0;
        if (auto f = spoiler_anim.find(key); f != spoiler_anim.end()) k = f->second;
        if (draw && !shadow && pc.span >= 0 && &pc == &first_piece_of(pieces, sp.spoiler, spans)) {
          k += ((open ? 1.f : 0.f) - k) * (1 - std::exp(-anim_dt * 14));
          if (std::fabs(k - (open ? 1.f : 0.f)) < 0.01f) k = open ? 1.f : 0.f;
          if (k == 0 && !open) spoiler_anim.erase(key);
          else spoiler_anim[key] = k;
        }
        const Rgba shown = bg.a ? bg : Rgba{0xff, 0xff, 0xff, 22};
        // unspoiler: no cover, the text in red until hovered/opened
        const Rgba cover = prefs.unspoiler ? Rgba{shown.r, shown.g, shown.b, 0} : Rgba{0x30, 0x30, 0x30, 255};
        auto lerp = [k](uint8_t a, uint8_t b) { return uint8_t(std::lround(a + (b - a) * k)); };
        bg = {lerp(cover.r, shown.r), lerp(cover.g, shown.g), lerp(cover.b, shown.b), lerp(cover.a, shown.a)};
        if (prefs.unspoiler) {
          const Rgba red{0xff, 0x44, 0x44, c.a};
          c = {lerp(red.r, c.r), lerp(red.g, c.g), lerp(red.b, c.b), c.a};
        } else {
          c.a = uint8_t(float(c.a) * k);
          if (k < 0.5f) underline = false;
        }
        if (hov && in.pressed && !in.consumed && !(sp.style & chatfmt::kLink)) {
          in.consumed = true;
          auto key = std::make_pair(l.seq, sp.spoiler);
          if (!spoilers_open.erase(key)) spoilers_open.insert(key);
        }
      }
      if (shadow) {
        if (c.a == 0) continue;
        text.draw_piece(pc, x, y, alpha(chat_shadow_for(c)), true);
        continue;
      }
      if (bg.a) {
        const float px = (sp.style & chatfmt::kMention) ? S(3) : S(1);  // a mention pill has room set aside
        batch.rrect({r.x - px, y + pc.y - S(0.5f), r.w + 2 * px, pc.h + S(1)}, S(3), alpha(bg));
        batch.flush(ren);
      }
      if (c.a) text.draw_piece(pc, x, y, alpha(c));
      if (c.a && (underline || (sp.style & chatfmt::kStrike))) {
        if (underline) batch.rect(r.x, r.y + r.h * 0.86f, r.w, line, alpha(c));
        if (sp.style & chatfmt::kStrike) batch.rect(r.x, r.y + r.h * 0.54f, r.w, line, alpha(c));
        batch.flush(ren);
      }
    }
    return sz;
  }

  // The first layout piece of spoiler `sid` (its animation steps once per frame there).
  static const Text::Piece& first_piece_of(const std::vector<Text::Piece>& pieces, int sid,
                                            const std::vector<chatfmt::Span>& spans) {
    for (const auto& pc : pieces)
      if (pc.span >= 0 && spans[size_t(pc.span)].spoiler == sid && (spans[size_t(pc.span)].style & chatfmt::kSpoiler))
        return pc;
    return pieces.front();
  }

  // Short single-line preview of a message for reply quotes.
  static std::string snippet(const std::string& t, size_t max_cp = 60) {
    size_t i = 0, n = 0;
    while (i < t.size() && n < max_cp) i = utf8_next(t, i), n++;
    std::string out = t.substr(0, i);
    std::replace(out.begin(), out.end(), '\n', ' ');
    if (i < t.size()) out += "…";
    return out;
  }

  // Message text for quotes: formatting removed, spoilers masked, mentions as names.
  std::string plain_preview(const ChatLine& l) {
    std::string out;
    int last_spoiler = -1;
    for (const auto& sp : formatted(l)) {
      if ((sp.style & chatfmt::kSpoiler) && !prefs.unspoiler) {
        if (sp.spoiler != last_spoiler) out += "▒▒▒";
        last_spoiler = sp.spoiler;
        continue;
      }
      last_spoiler = -1;
      if (sp.style & chatfmt::kMention) {
        if (const Participant* p = find_any(sp.ref)) {
          out += "@" + p->name;
          continue;
        }
      }
      out += sp.text;
    }
    return out;
  }

  const ChatLine* find_chat(std::string_view id) const {
    const auto& c = client.chat();
    for (auto it = c.rbegin(); it != c.rend(); ++it)
      if (it->id == id) return &*it;
    return nullptr;
  }

  // Height of one chat line as drawn (quote + name/body), plus spacing.
  float kReplyCol() const { return S(20); }  // chat: width of the reply-button column
  // When the name (plus timestamp / id) leaves too little room beside it, the
  // message goes on its own line under the name (narrow sidebar).
  bool chat_body_below(float name_w, int wrap_total) const { return float(wrap_total) - name_w - S(6) < S(120); }
  int chat_body_wrap(float name_w, int wrap_total) const {
    return chat_body_below(name_w, wrap_total) ? std::max(int(S(40)), wrap_total - int(S(10)))
                                               : wrap_total - int(name_w) - int(S(6));
  }
  float chat_line_h(const ChatLine& l, int wrap_total) {
    auto ns = chat_name_size(l);
    ns.w += chat_prefix_w(l);
    const int wrap = chat_body_wrap(ns.w, wrap_total);
    const auto bs = chat_body(l, 0, 0, wrap, 1, false, false);
    const float body_h = chat_body_below(ns.w, wrap_total) ? ns.h + bs.h : std::max(ns.h, bs.h);
    return body_h + (l.reply_to.empty() ? 0 : text.line_height(Font::Small) + S(1)) + S(2);
  }

  void start_reply(const ChatLine& l) {
    if (reply.id == l.id) {  // clicking the same message again cancels
      reply = {};
      return;
    }
    reply = {l.id, l.author_name, l.dm && !l.dm_outgoing ? l.author_user_id : "", l.dm,
             l.dm ? Rgba{0xff, 0xaa, 0xee, 255} : readable_on_dark(l.author_color)};
    if (l.dm && !l.dm_outgoing) {  // replying to a DM answers by DM
      dm_target = l.author_user_id.empty() ? l.author_id : l.author_user_id;
      dm_target_name = l.author_name;
    } else if (l.dm && !l.dm_other_user_id.empty()) {  // replying to one you sent: to the same person
      dm_target = l.dm_other_user_id;
      dm_target_name = l.dm_other_name;
    }
    if (focus != &chat_input) set_focus(&chat_input);
  }

  // The name part of a chat line, in colored pieces. Like the site, DMs show
  // a pink "To"/"From" (or "DM" and "->" for a DM between others, which
  // admins can see) and each person's name in their own color.
  struct NameSeg {
    std::string t;
    Rgba c;
    Font f = Font::Normal;
    const SiteImg* img = nullptr;  // a hat, drawn before the name
  };
  std::vector<NameSeg> chat_name_segs(const ChatLine& l) const {
    const Rgba pink{0xff, 0x55, 0xff, 255};
    auto col = [&](Rgba c) { return prefs.chat_no_colors ? Rgba{0xee, 0xee, 0xee, 255} : c; };
    const std::string author = l.author_name.empty() ? "?" : l.author_name;
    const std::string other = l.dm_other_name.empty() ? "?" : l.dm_other_name;
    if (!l.dm) {
      if (const SiteImg* h = l.system ? nullptr : hat_of(l.author_id))  // like the hats script: before the name
        return {{"", {}, Font::Normal, h}, {author + ":", col(l.author_color)}};
      return {{author + ":", col(l.author_color)}};
    }
    // the pink "To" / "From" / "DM" is part of the prefix, left of the id (chat_dm_label)
    if (l.dm_outgoing) return {{other + ":", col(l.dm_other_color)}};
    if (!l.dm_others) return {{author + ":", col(l.author_color)}};
    std::vector<NameSeg> v{{author, col(l.author_color)}, {" -> ", pink}};
    if (prefs.chat_ids && !l.dm_other_user_id.empty())  // the recipient's id too, like the site's id2
      v.push_back({l.dm_other_user_id.substr(0, 6) + " ", kWhite, Font::Mono});
    v.push_back({other + ":", col(l.dm_other_color)});
    return v;
  }
  Text::Size chat_name_size(const ChatLine& l) {
    Text::Size sz{0, text.line_height(Font::Normal)};
    for (const auto& sg : chat_name_segs(l)) sz.w += sg.img ? S(16) + S(4) : text.measure(sg.f, sg.t).w;
    return sz;
  }
  float draw_chat_name(const ChatLine& l, float x, float y, const std::function<Rgba(Rgba)>& alpha, bool shadow) {
    const float x0 = x;
    const float y_mono = y + (text.line_height(Font::Normal) - text.line_height(Font::Mono)) / 2;
    for (const auto& sg : chat_name_segs(l)) {
      if (sg.img) {
        if (!shadow) {
          batch.flush(ren);
          blit(*sg.img, x, y + std::round((text.line_height(Font::Normal) - S(16)) / 2), 1, float(alpha(kWhite).a) / 255.f);
        }
        x += S(16) + S(4);
        continue;
      }
      x += text.draw(sg.f, sg.t, x, sg.f == Font::Mono ? y_mono : y, alpha(shadow ? chat_shadow_for(sg.c) : sg.c), 0, shadow).w;
    }
    return x - x0;
  }
  // "[12:34] a1b2c3 " per the chat settings
  // Like the site's `new Date(t).toLocaleTimeString()`: the system's time
  // format (e.g. "3:04:05 PM" in en-US, "15:04:05" in 24-hour locales).
  static std::string locale_time(double t_ms) {
    static const bool init = [] { return std::setlocale(LC_TIME, "") != nullptr; }();
    (void)init;
    const std::time_t tt = std::time_t(t_ms / 1000);
    std::tm tm{};
    localtime_r(&tt, &tm);
    char b[64];
    if (!std::strftime(b, sizeof b, "%X", &tm)) return {};
    std::string out = b;
    // browsers write the hour unpadded in 12-hour locales ("3:04:05 PM")
    const bool twelve = std::strftime(b, sizeof b, "%p", &tm) && b[0] && out.find(b) != std::string::npos;
    if (twelve && out.size() > 1 && out[0] == '0' && std::isdigit(uint8_t(out[1]))) out.erase(0, 1);
    return out;
  }
  // The site's prefix spans: .timestamp and .id, both monospace with an 8 px gap
  std::string chat_ts(const ChatLine& l) const { return prefs.chat_timestamps && l.t > 0 ? locale_time(l.t) : std::string(); }
  // the full id the chat line shows (a DM you sent shows the recipient's, like the site)
  const std::string& chat_full_id(const ChatLine& l) const {
    return l.dm && l.dm_outgoing ? l.dm_other_user_id : l.author_user_id;
  }
  std::string chat_idstr(const ChatLine& l) const {
    const std::string& id = chat_full_id(l);
    return prefs.chat_ids && !id.empty() && !l.system ? id.substr(0, 6) : std::string();
  }
  // like the site: clicking a chat id copies the full _id and shows "Copied" for 2.5 s
  uint64_t chat_id_copied_seq = 0;
  double chat_id_copied_t = -1e18;
  // like the site: a DM's pink "To" / "From" / "DM" comes after the timestamp, before the id
  static const char* chat_dm_label(const ChatLine& l) {
    if (!l.dm) return nullptr;
    return l.dm_outgoing ? "To" : l.dm_others ? "DM" : "From";
  }
  float chat_prefix_w(const ChatLine& l) {
    float w = 0;
    if (auto ts = chat_ts(l); !ts.empty()) w += text.measure(Font::Mono, ts).w + S(8);
    if (const char* dl = chat_dm_label(l)) w += text.measure(Font::Normal, dl).w + S(5);
    if (auto id = chat_idstr(l); !id.empty()) w += text.measure(Font::Mono, id).w + S(8);
    return w;
  }
  // timestamp and id in the chat's default white
  float draw_chat_prefix(const ChatLine& l, float x, float y, Rgba id_c, Rgba ts_c, bool shadow) {
    const float y_mono = y + (text.line_height(Font::Bold) - text.line_height(Font::Mono)) / 2;
    float w = 0;
    if (auto ts = chat_ts(l); !ts.empty()) w += text.draw(Font::Mono, ts, x + w, y_mono, ts_c, 0, shadow).w + S(8);
    if (const char* dl = chat_dm_label(l)) {
      const Rgba pink{0xff, 0x55, 0xff, ts_c.a};
      w += text.draw(Font::Normal, dl, x + w, y, shadow ? id_c : pink, 0, shadow).w + S(5);
    }
    if (auto id = chat_idstr(l); !id.empty()) {
      const bool copied = l.seq == chat_id_copied_seq && now_ms - chat_id_copied_t < 2500;
      const float iw = text.measure(Font::Mono, id).w;  // the slot keeps its width ("Copied" is 6 too)
      const FRect ir{x + w - S(2), y, iw + S(4), text.line_height(Font::Normal)};
      const bool hov = !shadow && hit(ir, Base);
      if (hov) {
        want_hand = true;
        if (in.pressed && !in.consumed) {
          in.consumed = true;
          set_clipboard(chat_full_id(l));
          chat_id_copied_seq = l.seq;
          chat_id_copied_t = now_ms;
        }
      }
      if (hov && !copied) {
        batch.rrect(ir, S(3), {0xff, 0xff, 0xff, 40});
        batch.flush(ren);
      }
      text.draw(Font::Mono, copied ? "Copied" : id, x + w, y_mono, id_c, 0, shadow);
      w += iw + S(8);
    }
    return w;
  }

  // Sidebar width limits: room for chat, and for the piano beside it.
  float sidebar_width(float want) const {
    const float lo = S(180), hi = std::max(lo, std::min(float(full_W) * 0.6f, float(full_W) - S(320)));
    return std::clamp(want, lo, hi);
  }

  // The sidebar's right edge: drag to resize, double-click for the default width.
  void sidebar_resize_handle() {
    const float edge = view_off;
    const bool over = std::fabs(raw_mx - edge) <= S(5) && in.my >= 0 && top_layer == Base;
    if (over && in.pressed && !in.consumed) {
      in.consumed = true;
      if (now_ms - sidebar_edge_click_t < 350) {
        sidebar_frac = kSidebarDefault;
        sidebar_edge_click_t = -1e9;
      } else {
        sidebar_drag = true;
        sidebar_edge_click_t = now_ms;
      }
    }
    if (sidebar_drag) {
      if (!in.held) {
        sidebar_drag = false;
        cfg.set("chat_sidebar_w", std::to_string(sidebar_frac));
      } else if (full_W > 0) {
        sidebar_frac = sidebar_width(raw_mx) / float(full_W);
      }
    }
    if (over || sidebar_drag) want_resize = true;
    // the edge: a faint line, brighter with a grip while hovered or dragged
    const float t = std::max(1.f, S(1));
    if (over || sidebar_drag) {
      batch.rect(edge - S(1.5f), 0, S(3), float(H), acc(uint8_t(sidebar_drag ? 220 : 150)));
      for (int i = -1; i <= 1; i++)
        batch.rrect({edge - S(2), float(H) / 2 + float(i) * S(7) - S(2), S(4), S(4)}, S(2), kWhite);
    } else {
      batch.rect(edge - t, 0, t, float(H), {0xff, 0xff, 0xff, 40});
    }
    batch.flush(ren);
  }

  void set_chat_sidebar(bool on) {
    chat_sidebar = on;
    cfg.set("chat_sidebar", on ? "1" : "0");
    chat_sc.reset();
  }

  // side: draw as the docked sidebar; dy: push the regular chat down (it slides
  // out below the bottom bar while the sidebar opens, and back in when it closes)
  // the floating chat, faded by room_chat_k: drawn straight when fully shown,
  // through a texture while fading (one alpha for the whole thing, like CSS opacity)
  void draw_chat_faded(double now, float dy) {
    if (room_chat_k <= 0.001f) return;
    if (room_chat_k >= 0.999f) return draw_chat(now, false, dy);
    // the main view may be drawn through a viewport (chat sidebar): match it
    SDL_Rect vp{};
    SDL_GetRenderViewport(ren, &vp);
    if (vp.w <= 0 || vp.h <= 0) return draw_chat(now, false, dy);
    if (!chat_fade_tex || chat_fade_w != vp.w || chat_fade_h != vp.h) {
      if (chat_fade_tex) SDL_DestroyTexture(chat_fade_tex);
      chat_fade_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, vp.w, vp.h);
      chat_fade_w = vp.w, chat_fade_h = vp.h;
      if (!chat_fade_tex) return draw_chat(now, false, dy);
      // drawing onto transparent pixels leaves premultiplied colour behind
      SDL_SetTextureBlendMode(chat_fade_tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    }
    batch.flush(ren);
    SDL_Texture* prev = SDL_GetRenderTarget(ren);
    SDL_SetRenderTarget(ren, chat_fade_tex);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_RenderClear(ren);
    draw_chat(now, false, dy);
    batch.flush(ren);
    SDL_SetRenderTarget(ren, prev);
    const float k = room_chat_k;
    SDL_SetTextureColorModFloat(chat_fade_tex, k, k, k);  // premultiplied: scale colour with alpha
    SDL_SetTextureAlphaModFloat(chat_fade_tex, k);
    const SDL_FRect dst{0, 0, float(vp.w), float(vp.h)};  // viewport coordinates
    SDL_RenderTexture(ren, chat_fade_tex, nullptr, &dst);
  }

  // the docked chat's floating panel, in window coordinates
  FRect sidebar_panel() const { return {S(4), S(4), std::max(S(20), view_off - S(8)), float(H) - S(8)}; }
  void draw_chat(double now, bool side, float dy = 0) {
    Text::NoShadow no_auto(text);  // chat draws the site's own #888 / #aaa shadow
    const float bar_h = S(40);
    // full width over the piano, like the site; or the whole sidebar
    const float cw = side ? std::max(S(40), view_off - S(12)) : std::max(S(200), float(W) - S(12));
    const float input_h = S(24);
    const float input_y = side ? float(H) - input_h - S(12) : float(H) - bar_h - input_h - S(6) + dy;
    const bool focused = focus == &chat_input || side;  // the sidebar always shows the full chat
    if (side) {
      // header: title + undock button
      const float hh = S(30), top = S(4);  // inside the floating panel
      text.draw(Font::Bold, "Chat", S(14), top + (hh - text.line_height(Font::Bold)) / 2 + S(2), kWhite);
      const char* ul = "⇤ Undock";
      const auto us = text.measure(Font::Small, ul);
      FRect ub{view_off - us.w - S(24), top + S(5), us.w + S(12), hh - S(6)};
      if (ub.x > S(60)) {
        const bool uh = hit(ub, Base);
        batch.rrect(ub, S(3), uh ? Rgba{0xff, 0xff, 0xff, 50} : Rgba{0xff, 0xff, 0xff, 20});
        batch.flush(ren);
        text.draw(Font::Small, ul, ub.x + S(6), ub.y + (ub.h - us.h) / 2, kWhite);
        if (clicked(ub, Base)) set_chat_sidebar(false);
      }
    }
    const bool replying = focus == &chat_input && !reply.id.empty();
    const float reply_h = replying ? S(24) : 0;
    // like the site: history reaches up to the piano whether or not chat is open
    const float area_bottom = input_y - S(4) - reply_h;
    // regular chat runs right up to the piano's frame, so lines scroll away under it
    const float area_h = side ? std::max(S(40), area_bottom - S(36))
                              : std::max(S(120), area_bottom - dy - (py + wkh + S(3)));
    const float area_top = area_bottom - area_h;
    // the open-chat panel rises from behind the bottom bar (and sinks when closed)
    const float k = side ? 1.f : chat_open_anim.pos / 100.f;
    if (k > 0.001f && !side) {  // (the sidebar has its own floating panel)
      // A panel like the dialogs', so open chat stands out from the room behind it:
      // rounded all round, with a light border and a shadow. It rises from
      // behind the bottom bar (clipped below the piano while it does).
      const float gap = S(4);  // between the piano and the panel's top
      const float ph = area_h + reply_h + input_h + S(8) + gap;
      const SDL_Rect pc{0, int(area_top - S(2)), int(cw + S(16)), int(H)};
      SDL_SetRenderClipRect(ren, &pc);
      const FRect pr{S(6), area_top - S(2) + (1 - k) * ph, cw, ph};
      batch.rrect({pr.x + S(2), pr.y + S(4), pr.w, pr.h}, S(8), {0, 0, 0, uint8_t(60 * k)});  // shadow
      batch.rrect(pr, S(8), ui(Rgba{0x18, 0x18, 0x1a, uint8_t(205 * k)}));
      batch.rring(pr, S(8), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, uint8_t(55 * k)}));
      batch.flush(ren);
      SDL_SetRenderClipRect(ren, nullptr);
    }
    if (focused) {
      if (in.wheel != 0 && (!side || in.mx < view_off)) chat_sc.target += in.wheel * S(60);
      // scroll range from the real content height (cached layouts make this cheap)
      float total = 0;
      for (const ChatLine& l : client.chat()) total += chat_line_h(l, int(cw - S(20) - kReplyCol()));
      chat_sc.target = std::clamp(chat_sc.target, 0.f, std::max(0.f, total - area_h + S(4)));
    } else {
      chat_sc.target = 0;
    }
    chat_sc.step(anim_dt);
    const auto& chat = client.chat();
    SDL_Rect clip{int(S(6)), int(area_top), int(cw), int(area_h)};
    SDL_SetRenderClipRect(ren, &clip);
    float y = area_bottom + chat_sc.pos;
    const int wrap_total = int(cw - S(20) - kReplyCol());
    const float quote_h = text.line_height(Font::Small) + S(1);
    const bool mouse_in_area = in.mx >= S(6) && in.mx < S(6) + cw && in.my >= area_top && in.my < area_bottom;
    auto it = chat.rbegin();
    if (prefs.chat_hide && !focused) it = chat.rend();  // "Hide chat": only the input box stays
    for (; it != chat.rend() && (y > area_top || !jump_to.empty()); ++it) {
      const ChatLine& l = *it;
      const float pre_w = chat_prefix_w(l);
      auto ns = chat_name_size(l);
      ns.w += pre_w;
      const bool below = chat_body_below(ns.w, wrap_total);
      const int wrap = chat_body_wrap(ns.w, wrap_total);
      const auto bs = chat_body(l, 0, 0, wrap, 1, false, false);
      const bool quoted = !l.reply_to.empty();
      const float body_h = below ? ns.h + bs.h : std::max(ns.h, bs.h);
      const float lh = body_h + (quoted ? quote_h : 0);
      y -= lh + S(2);
      if (!jump_to.empty() && l.id == jump_to) {  // bring the replied-to message into view
        chat_sc.target = std::max(0.f, chat_sc.target + (area_top + area_h * 0.35f) - y);
        flash_seq = l.seq;
        flash_t = now_ms;
        jump_to.clear();
      }
      if (y > area_bottom || y + lh < area_top) continue;  // not visible
      const float x = S(12) + kReplyCol();  // the reply button sits in the column to the left
      // closed chat: older lines fade out toward the top, like the site
      float fade = 1;
      if (!focused) fade = std::clamp((y + lh - area_top) / (area_h * 0.6f), 0.f, 1.f);
      if (fade <= 0.02f) continue;
      auto alpha = [&](Rgba c) {
        c.a = uint8_t(float(c.a) * fade);
        return c;
      };
      const float by = y + (quoted ? quote_h : 0);
      const float bx = below ? x + S(10) : x + ns.w + S(6);
      const float body_y = below ? by + ns.h : by;
      const bool can_reply = !l.system && !l.id.empty() && client.online() && !l.dm_others;  // like the site: no reply to others' DMs
      // the hover target: the whole row with chat open, just the text when closed
      const float content_w = below ? std::max(ns.w, bx - x + bs.w) : bx - x + bs.w;
      FRect row{S(8), y - S(1), focused ? cw - S(4) : x - S(8) + content_w + S(8), lh + S(2)};
      const bool hov = can_reply && mouse_in_area && row.contains(in.mx, in.my) && top_layer == Base;
      const bool target = !reply.id.empty() && l.id == reply.id;
      const float flash = l.seq == flash_seq ? float(std::clamp(1 - (now_ms - flash_t) / 1500, 0.0, 1.0)) : 0.f;
      const float hk = hover_k(uint64_t(l.seq) * 131ull + 14, hov);
      if (hk > 0 || target || flash > 0) {
        uint8_t a = uint8_t(std::max({18.f * hk, target ? 30.f : 0.f, 70 * flash}));
        batch.rrect(row, S(3), {0xff, 0xff, 0xff, a});
        if (target) batch.rect(row.x, row.y, S(3), row.h, reply.color);  // accent on the message being answered
        batch.flush(ren);
      }
      if (quoted) {
        const ChatLine* orig = find_chat(l.reply_to);
        std::string q = orig ? (orig->author_name.empty() ? std::string("?") : orig->author_name) + ": " +
                                   snippet(plain_preview(*orig))
                             : std::string("original message not loaded");
        const float qx = x + S(16);
        const auto qs = text.measure(Font::Small, q);
        FRect qr{qx - S(2), y, qs.w + S(4), quote_h};
        const bool qh = orig && qr.contains(in.mx, in.my) && top_layer == Base;
        // connector: from the name up and right into the quote
        const Rgba lc = alpha({0x88, 0x88, 0x88, 200});
        const float t = std::max(1.f, S(1.5f));
        batch.rect(x + S(4), y + quote_h / 2, t, quote_h / 2 + S(2), lc);
        batch.rect(x + S(4), y + quote_h / 2, S(9), t, lc);
        batch.flush(ren);
        {
          const float o = std::max(1.f, std::round(S(1)));
          text.draw(Font::Small, q, qx + o, y + o, alpha(chat_shadow_for({})), 0, true);
        }
        text.draw(Font::Small, q, qx, y, alpha(qh ? Rgba{0xff, 0xff, 0xff, 255} : Rgba{0xa0, 0xa0, 0xa0, 255}));
        if (qh) want_hand = true;
        if (qh && in.pressed && !in.consumed) {  // jump to the original
          in.consumed = true;
          jump_to = l.reply_to;
          if (focus != &chat_input) set_focus(&chat_input);
        }
      }
      if (text_shadow_k() > 0) {  // like the site: text-shadow 1px 1px, #888 (#aaa while chatting), keeps dark names readable
        const float o = std::max(1.f, std::round(S(1)));
        draw_chat_prefix(l, x + o, by + o, alpha(chat_shadow_for({})), alpha(chat_shadow_for({})), true);
        draw_chat_name(l, x + pre_w + o, by + o, alpha, true);
        chat_body(l, bx + o, body_y + o, wrap, fade, true, true);
      }
      draw_chat_prefix(l, x, by, alpha(kWhite), alpha(kWhite), false);  // timestamp and id in white
      draw_chat_name(l, x + pre_w, by, alpha, false);
      chat_body(l, bx, body_y, wrap, fade, true, false);  // links/spoilers take their clicks first
      if (can_reply) {  // the reply button: always there, brighter on hover
        const float nh = text.line_height(Font::Normal);
        const FRect rb{S(9), by + (nh - S(18)) / 2, kReplyCol() - S(1), S(18)};
        const bool rh = mouse_in_area && rb.contains(in.mx, in.my) && top_layer == Base;
        const float rk = hover_k(uint64_t(l.seq) * 131ull + 15, rh);
        const bool is_target = !reply.id.empty() && l.id == reply.id;
        if (rk > 0 || is_target) {
          batch.rrect(rb, S(3), alpha({0xff, 0xff, 0xff, uint8_t(is_target ? 40 : 34 * rk)}));
          batch.flush(ren);
        }
        const char* ic = "↩";
        const auto is = text.measure(Font::Normal, ic);
        const Rgba ic_c = is_target ? acc_text() : mix(Rgba{0x9a, 0x9a, 0x9a, 200}, kWhite, rk);
        {
          const float o = std::max(1.f, std::round(S(1)));
          text.draw(Font::Normal, ic, rb.x + (rb.w - is.w) / 2 + o, rb.y + (rb.h - is.h) / 2 + o, alpha(chat_shadow_for({})), 0, true);
        }
        text.draw(Font::Normal, ic, rb.x + (rb.w - is.w) / 2, rb.y + (rb.h - is.h) / 2, alpha(ic_c));
        if (rh) want_hand = true;
        if (rh && in.pressed && !in.consumed) {
          in.consumed = true;
          start_reply(l);
          if (focus != &chat_input) set_focus(&chat_input);
        }
      }
      // click (or right-click) a message to reply to it; works with chat closed too
      if (hov && (in.pressed || in.rpressed) && !in.consumed) {
        in.consumed = true;
        start_reply(l);
      }
    }
    if (!jump_to.empty()) jump_to.clear();  // the original is no longer in history
    SDL_SetRenderClipRect(ren, nullptr);

    if (replying) {
      const ChatLine* orig = find_chat(reply.id);
      const float ry = input_y - reply_h - S(2);
      FRect bar{S(10), ry, cw - S(8), reply_h};
      batch.rrect(bar, S(3), {0xff, 0xff, 0xff, 18});
      batch.rect(bar.x, bar.y, S(3), bar.h, reply.color);
      batch.flush(ren);
      const float ty = ry + (reply_h - text.line_height(Font::Small)) / 2;
      const Rgba dim{0xb0, 0xb0, 0xb0, 255};
      float tx = bar.x + S(10);
      tx += text.draw(Font::Small, "↩ Replying to ", tx, ty, dim).w;
      tx += text.draw(Font::Normal, reply.name, tx, ry + (reply_h - text.line_height(Font::Normal)) / 2, reply.color).w;
      if (orig) {
        SDL_Rect c{int(tx), int(ry), int(std::max(0.f, bar.x + bar.w - S(110) - tx)), int(reply_h)};
        SDL_SetRenderClipRect(ren, &c);
        text.draw(Font::Small, ": " + snippet(plain_preview(*orig), 80), tx, ty, dim);
        SDL_SetRenderClipRect(ren, nullptr);
      }
      const char* esc = "Esc to cancel  ✕";
      const float ew = text.measure(Font::Small, esc).w;
      FRect xb{bar.x + bar.w - ew - S(10), ry, ew + S(8), reply_h};
      const bool xh = xb.contains(in.mx, in.my);
      text.draw(Font::Small, esc, xb.x + S(4), ty, xh ? kWhite : Rgba{0x88, 0x88, 0x88, 255});
      if (clicked(xb, Base)) reply = {};
    }
    FRect ir{S(10), input_y, cw - S(8), input_h};
    anchors["chat"] = {ir.x - view_off * float(side), ir.y, ir.w, ir.h};  // in main-view coordinates
    if (focus == &chat_input) {
      std::string ph = dm_target.empty() ? "You can chat with this thing." : "DM to " + dm_target_name;
      field(ir, chat_input, Base, false, ph, true);
    } else {
      batch.rrect(ir, S(2), {0, 0, 0, 70});
      batch.flush(ren);
      if (chat_input.empty()) {
        text.draw(Font::Normal, "You can chat with this thing.", ir.x + S(4),
                  ir.y + (ir.h - text.line_height(Font::Normal)) / 2, {0xdd, 0xdd, 0xdd, 200});
      } else {  // keep showing the unsent draft; Enter or a click picks it back up
        SDL_Rect c{int(ir.x + S(4)), int(ir.y), int(ir.w - S(8)), int(ir.h)};
        SDL_SetRenderClipRect(ren, &c);
        const std::string pre = dm_target.empty() ? "" : "DM to " + dm_target_name + ": ";
        text.draw(Font::Normal, pre + chat_input, ir.x + S(4), ir.y + (ir.h - text.line_height(Font::Normal)) / 2,
                  {0xee, 0xee, 0xee, 210});
        SDL_SetRenderClipRect(ren, nullptr);
      }
      if (clicked(ir, Base)) set_focus(&chat_input);
    }
    (void)now;
  }

  // Thick line as two triangles (the batch only does axis-aligned rects).
  void line(float x0, float y0, float x1, float y1, float t, Rgba c) {
    const float dx = x1 - x0, dy = y1 - y0, len = std::max(1e-3f, std::sqrt(dx * dx + dy * dy));
    const float nx = -dy / len * t / 2, ny = dx / len * t / 2;
    batch.tri(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, c);
    batch.tri(x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, c);
  }

  static constexpr float kVolIconW = 20;  // unscaled widths, for layout
  static constexpr float kVolPctW = 38;
  float volume_control_w(float track_w) const { return S(kVolIconW) + S(8) + track_w + S(8) + S(kVolPctW); }

  // Speaker (click: mute/unmute) + slider (drag, click, mouse wheel) + percentage.
  // (x, cy): left edge and vertical center. `id` keeps drags apart between instances.
  void volume_control(float x, float cy, float track_w, int layer, int id) {
    if (!audio.is_open()) return;
    Synth& syn = *audio.synth();
    float v = syn.volume();
    const Rgba fg{0xee, 0xee, 0xee, 255}, dimc{0xff, 0xff, 0xff, 70};
    // speaker icon
    FRect icon{x - S(4), cy - S(12), S(kVolIconW) + S(8), S(24)};  // a little generous to click
    const bool ih = hit(icon, layer);
    const Rgba ic = ih ? kWhite : fg;
    const float ix = x + S(2);
    batch.rect(ix, cy - S(3), S(4), S(6), ic);
    batch.tri(ix + S(4), cy - S(3), ix + S(9), cy - S(7), ix + S(9), cy + S(7), ic);
    batch.tri(ix + S(4), cy - S(3), ix + S(9), cy + S(7), ix + S(4), cy + S(3), ic);
    if (v <= 0.001f) {  // muted: an x
      line(ix + S(11), cy - S(4), ix + S(17), cy + S(4), S(1.6f), ic);
      line(ix + S(11), cy + S(4), ix + S(17), cy - S(4), S(1.6f), ic);
    } else {  // sound waves grow with the level
      batch.rect(ix + S(11), cy - S(2.5f), S(1.6f), S(5), ic);
      if (v > 0.33f) batch.rect(ix + S(14), cy - S(4.5f), S(1.6f), S(9), ic);
      if (v > 0.66f) batch.rect(ix + S(17), cy - S(6.5f), S(1.6f), S(13), ic);
    }
    if (clicked(icon, layer)) {
      if (v > 0.001f) {
        unmuted_volume = v;
        syn.set_volume(0);
      } else {
        syn.set_volume(unmuted_volume > 0.02f ? unmuted_volume : 0.8f);
      }
      v = syn.volume();
    }
    // track
    const float tx = x + S(kVolIconW) + S(8);
    FRect track{tx, cy - S(2), track_w, S(4)};
    FRect grab{tx - S(6), cy - S(11), track_w + S(12), S(22)};
    const bool gh = hit(grab, layer);
    if (in.pressed && gh) {
      vol_drag = id;
      in.consumed = true;
    }
    if (!in.held && vol_drag == id) vol_drag = 0;
    FRect whole{x, cy - S(12), volume_control_w(track_w), S(24)};
    if (id == 1) anchors["volume"] = whole;
    if (in.wheel != 0 && hit(whole, layer)) {
      syn.set_volume(std::clamp(std::round((v + in.wheel * 0.05f) * 20.f) / 20.f, 0.f, 1.f));
      in.wheel = 0;  // don't also scroll whatever is underneath
    }
    if (vol_drag == id) syn.set_volume(std::clamp((in.mx - tx) / track_w, 0.f, 1.f));
    v = syn.volume();
    if (img_volume) {  // the site's wedge: bright up to the level, faint past it
      batch.flush(ren);
      const float th = S(10);
      SDL_FRect d{track.x, cy - th / 2, track.w, th};
      SDL_SetTextureAlphaModFloat(img_volume.t, 0.3f);
      SDL_RenderTexture(ren, img_volume.t, nullptr, &d);
      SDL_FRect s{0, 0, img_volume.w * v, img_volume.h};
      d.w = track.w * v;
      SDL_SetTextureAlphaModFloat(img_volume.t, 1.f);
      if (v > 0) SDL_RenderTexture(ren, img_volume.t, &s, &d);
    } else {
      batch.rrect(track, S(2), dimc);
      batch.rrect({track.x, track.y, track.w * v, track.h}, S(2), acc());
    }
    const float kr = (gh || vol_drag == id) ? S(7) : S(6);
    batch.rrect({track.x + track.w * v - kr, cy - kr, 2 * kr, 2 * kr}, kr, kWhite);
    batch.flush(ren);
    char pct[8];
    std::snprintf(pct, sizeof pct, "%d%%", int(std::lround(v * 100)));
    text.draw(Font::Small, pct, tx + track_w + S(10), cy - text.line_height(Font::Small) / 2, fg);
  }

  void draw_bottom_bar() {
    const float bar_h = S(40);
    const float y = float(H) - bar_h;
    batch.rect(0, y, float(W), bar_h, room_color2());  // like the site: solid color2
    batch.flush(ren);
    float x = S(8);
    // contents sit a little above center: clear of the note quota bar along the bottom edge
    const float lift = S(2);
    const float bh = S(26), by = y + (bar_h - bh) / 2 - lift;
    auto btn = [&](std::string_view label, bool enabled = true, bool active = false, const char* id = nullptr,
                   const SiteImg* ic = nullptr) {
      const float w = button_w(label, ic);
      FRect r{x, by, w, bh};
      x += w + S(6);
      if (id) anchors[id] = r;
      return button(r, label, Base, enabled, active, ic);
    };
    // the room selector stands out from the plain buttons: the room's color,
    // a border, bold text and a minimum width
    std::string room = !client.online() ? "(Offline mode)" : client.channel().id.empty() ? "(unnamed room)"
                                                                                       : client.channel().id;
    if (utf8_count(room) > 40) {
      size_t i = 0;
      for (int n = 0; n < 40; n++) i = utf8_next(room, i);
      room = room.substr(0, i) + "…";
    }
    if (const SiteImg* ci = icon("chat")) {
      if (btn("Chat", true, chat_sidebar, "chat-sidebar-btn", ci)) set_chat_sidebar(!chat_sidebar);
    } else if (btn("◧ Chat", true, chat_sidebar, "chat-sidebar-btn")) {
      set_chat_sidebar(!chat_sidebar);
    }
    {  // back / forward through the rooms visited
      const bool can_back = client.online() && room_hist_i > 0;
      const bool can_fwd = client.online() && room_hist_i + 1 < int(room_hist.size());
      auto nav = [&](const char* l, bool en, int dir) {
        FRect r{x, by, bh, bh};
        x += bh + S(3);
        if (button(r, l, Base, en)) {
          room_hist_i += dir;
          room_nav = true;
          client.set_channel(room_hist[size_t(room_hist_i)]);
        }
      };
      nav("◀", can_back, -1);
      nav("▶", can_fwd, +1);
      x += S(3);
    }
    const std::string rlabel = img_arrow ? room : room + "  ▾";
    // capped on narrow windows so the buttons keep their room (the name is clipped)
    const float rw = std::min(std::max(S(150), text.measure(Font::Bold, rlabel).w + S(24) + (img_arrow ? S(24) : 0)),
                              std::max(S(100), float(W) * 0.3f));
    FRect rr{x, by - S(1), rw, bh + S(2)};
    anchors["room"] = rr;
    x += rw + S(10);
    const bool rhov = client.online() && hit(rr, Base);
    Rgba rc = hex_or(client.channel().settings.color, {0x3b, 0x50, 0x54, 255});
    auto mix = [](Rgba a, Rgba b, float t) {
      return Rgba{uint8_t(a.r + (b.r - a.r) * t), uint8_t(a.g + (b.g - a.g) * t), uint8_t(a.b + (b.b - a.b) * t), 255};
    };
    const float rk = hover_k(rr, rhov, 12);
    rc = mix(rc, kWhite, room_list_open ? 0.35f : 0.12f + 0.13f * rk);
    if (!client.online()) rc = {0x44, 0x44, 0x44, 255};
    batch.rrect(rr, S(4), rc);
    batch.rring(rr, S(4), std::max(1.f, S(1)), {0xff, 0xff, 0xff, uint8_t(room_list_open || rhov ? 200 : 110)});
    batch.flush(ren);
    if (img_arrow) {  // like the site: a grey "expand" box with the arrow on the right
      const float ew = S(24);
      batch.rect(rr.x + rr.w - ew, rr.y + S(1), ew - S(1), rr.h - S(2), {0x77, 0x77, 0x77, 255});
      batch.flush(ren);
      // only the arrow's visible pixels (13x7 at 2,7 in the 16x16 image), centered in the box;
      // up: the list opens upward; flipped (not rotated, which smears it) while open
      const SDL_FRect s{2, 7, 13, 7};
      const float zoom = std::max(1.f, std::round(S(1)));
      blit(img_arrow, rr.x + rr.w - ew + (ew - 13 * zoom) / 2, rr.y + (rr.h - 7 * zoom) / 2, zoom / S(1), 1.f, &s, 0,
           room_list_open ? SDL_FLIP_VERTICAL : SDL_FLIP_NONE);
    }
    {
      const bool light_btn = luminance(rc) > 0.6f;
      Rgba tc = light_btn ? kBlack : kWhite;
      // like the site's #room .info.not-visible: hidden rooms in light blue (#8cf),
      // a darker blue where the room's color makes the button light
      if (client.online() && !client.channel().settings.visible)
        tc = light_btn ? Rgba{0x1f, 0x6f, 0xb8, 255} : Rgba{0x88, 0xcc, 0xff, 255};
      const auto ts = text.measure(Font::Bold, rlabel);
      const SDL_Rect rc_clip{int(rr.x), int(rr.y), int(rr.w - (img_arrow ? S(26) : S(4))), int(rr.h)};
      SDL_SetRenderClipRect(ren, &rc_clip);
      text.draw(Font::Bold, rlabel, rr.x + S(12), rr.y + (rr.h - ts.h) / 2, tc);
      SDL_SetRenderClipRect(ren, nullptr);
    }
    if (client.online() && clicked(rr, Base)) {
      room_list_open = !room_list_open;
      if (room_list_open && focus == &chat_input) set_focus(nullptr);  // typed text stays for later
      room_sc.reset();
      client.subscribe_room_list(room_list_open);
    }
    // the plain buttons: New Room, Play Alone, MIDI, Settings, the room's
    // (Room Settings, Drop Crown), Sustain, the sound, then staff buttons; laid
    // out below, the ones that don't fit go in the "⋯" menu
    std::vector<BarItem> items;
    items.push_back({"New Room...", client.online(), false, "new-room-btn", [this](float) { open_modal(Modal::NewRoom); }});
    const bool live = client.online() || client.status() == MppClient::Status::Connecting;
    items.push_back({live ? "Play Alone" : "Go Online", true, false, "play-alone-btn", [this, live](float) {
                       if (live) play_alone();
                       else require_ack(client.options().url, [this] { client.connect(client.options()); });
                     }});
    if (midi.available())
      items.push_back({"MIDI In/Out", true, midi_dialog_open(), "midi-btn", [this](float) { toggle_midi_dialog(); }});
    items.push_back({"Settings", true, false, "settings-btn", [this](float) { open_modal(Modal::Settings); }});
    if (client.is_owner() || (client.online() && client.has_permission("chsetAnywhere")))
      items.push_back({"Room Settings", true, false, "room-settings-btn", [this](float) { open_modal(Modal::RoomSettings); }});
    if (client.is_owner()) items.push_back({"Drop Crown", true, false, nullptr, [this](float) { client.give_crown(""); }});
    items.push_back({client.auto_sustain() ? "Sustain: auto" : "Sustain: pedal", true, client.auto_sustain(), nullptr,
                     [this](float) { client.set_auto_sustain(!client.auto_sustain()); }});
    if (audio.is_open()) {
      std::string sn = audio.sound_name();
      if (utf8_count(sn) > 26) {
        size_t i = 0;
        for (int c = 0; c < 25; c++) i = utf8_next(sn, i);
        sn = sn.substr(0, i) + "…";
      }
      items.push_back({sn + (audio.loading() ? " (loading)" : "") + "  ▴", true,
                       sound_list_open, "sound-btn",
                       [this](float bx) {
                         sound_list_open = !sound_list_open;
                         sound_anchor_x = bx;
                         sound_sc.reset();
                         if (sound_list_open) sf_files = AudioOut::find_soundfonts();
                       }});
    }
    if (client.online()) {  // staff buttons, last,, only with the permission
      const auto& cs = client.channel().settings;
      if (client.has_permission("clearChat"))
        items.push_back({"Clear Chat", true, false, "clearchat-btn", [this](float) {
                           ask("Clear chat", "Are you sure you want to clear chat?", nullptr,
                               [this](const std::string&) { client.clear_chat(); });
                         }});
      if (!cs.lobby && !client.is_owner() &&
          (client.has_permission("chownAnywhere") || (!cs.owner_id.empty() && cs.owner_id == client.own_user_id())))
        items.push_back({"Get Crown", true, false, "getcrown-btn", [this](float) { client.give_crown(client.own_id()); }});
      if (client.has_permission("vanish")) {
        const Participant* me = client.own();
        const bool v = me && me->vanished;
        items.push_back({v ? "Unvanish" : "Vanish", true, v, "vanish-btn", [this, v](float) { client.set_vanish(!v); }});
      }
    }

    // Right side: the volume (the connection status is in the top-right corner).
    // As the window narrows: the slider shrinks, then buttons move into "⋯",
    // and finally the volume does too. Nothing ever lands on the names.
    const float right = float(W) - S(10), gap = S(6);
    std::vector<float> iw;
    float total = 0;
    for (auto& it : items) {
      iw.push_back(button_w(it.label, bar_icon(it)));
      total += iw.back() + gap;
    }
    const bool has_vol = audio.is_open();
    const float more_w = text.measure(Font::Normal, "⋯").w + S(24);
    auto vol_w = [&](float tw) { return has_vol ? volume_control_w(tw) + S(16) : 0.f; };
    float track_w = S(110);
    bool show_vol = has_vol;
    size_t n_fit = items.size();
    if (x + total + vol_w(S(110)) <= right) {
    } else if (x + total + vol_w(S(50)) <= right) {
      track_w = std::clamp(right - x - total - S(16) - (has_vol ? volume_control_w(0) : 0), S(50), S(110));
    } else {
      track_w = S(50);
      float lim = right - more_w - gap - vol_w(track_w);
      if (has_vol && lim - x < S(90)) {  // too tight even for that: the volume goes in the menu too
        show_vol = false;
        lim = right - more_w - gap;
      }
      n_fit = 0;
      float cx = x;
      while (n_fit < items.size() && cx + iw[n_fit] <= lim) cx += iw[n_fit++] + gap;
    }
    more_items.clear();
    more_has_volume = has_vol && !show_vol;
    for (size_t i = 0; i < items.size(); i++) {
      if (i < n_fit) {
        const float bx = x;
        if (btn(items[i].label, items[i].enabled, items[i].active, items[i].id, bar_icon(items[i]))) items[i].act(bx);
      } else {
        more_items.push_back(std::move(items[i]));
      }
    }
    if (!more_items.empty() || more_has_volume) {
      FRect r{x, by, more_w, bh};
      more_rect = r;
      for (auto& it : more_items)  // notifications aimed at a hidden button point here
        if (it.id) anchors[it.id] = r;
      if (more_has_volume) anchors["volume"] = r;
      if (button(r, "⋯", Base, true, more_open)) {
        more_open = !more_open;
        more_open_t = now_ms;
      }
      x += more_w + gap;
    } else {
      more_open = false;
    }
    if (show_vol) {
      const float vx = right - volume_control_w(track_w);
      volume_control(vx, y + bar_h / 2 - lift, track_w, Base, 1);
    }

    // note quota: the site's 3 px strip along the bottom edge. Yellow is what
    // is left, orange is spent; spending shows at once, refills glide over 2 s.
    const auto& q = client.quota();
    const float frac = q.max() ? std::round(float(q.points()) / float(q.max()) * 100) / 100 : 0;
    if (frac != quota_to) {
      if (frac < quota_to || frac < quota_shown) {
        quota_shown = quota_from = frac;
      } else {
        quota_from = quota_shown;
      }
      quota_to = frac;
      quota_anim_t = now_ms;
    }
    if (quota_shown != quota_to) {
      const float t = float(std::clamp((now_ms - quota_anim_t) / 2000.0, 0.0, 1.0));
      quota_shown = quota_from + (quota_to - quota_from) * t;
    }
    const float qh = std::max(2.f, S(3));
    batch.rect(0, float(H) - qh, float(W), qh, {0xff, 0x88, 0x00, 255});
    batch.rect(0, float(H) - qh, float(W) * quota_shown, qh, {0xff, 0xdd, 0x00, 255});
    batch.flush(ren);
  }

  void draw_room_list() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    // unrolls up out of the bottom bar (~220 ms) and collapses back down (~180 ms)
    if (prefs.reduce_motion) room_k = room_list_open ? 1.f : 0.f;
    else if (room_list_open) room_k = std::min(1.f, room_k + anim_dt / 0.22f);
    else room_k = std::max(0.f, room_k - anim_dt / 0.18f);
    if (room_k <= 0) return;
    const float ek = room_list_open ? 1 - (1 - room_k) * (1 - room_k) * (1 - room_k)  // ease-out cubic
                                    : room_k * room_k * (3 - 2 * room_k);            // smoothstep down
    // while collapsing it is only a picture: no hovers or clicks
    struct InputGuard {  // blocks input for this function only, then puts it back
      bool& c;
      bool was, active;
      ~InputGuard() {
        if (active) c = was;
      }
    } guard{in.consumed, in.consumed, !room_list_open};
    if (!room_list_open) in.consumed = true;
    std::vector<const ChannelInfo*> rooms;
    for (auto& r : client.rooms())
      rooms.push_back(&r);  // the server sends hidden rooms only to those allowed to see them (admins)
    std::stable_sort(rooms.begin(), rooms.end(), [](auto* a, auto* b) {
      if (a->settings.lobby != b->settings.lobby) return a->settings.lobby;
      return a->count > b->count;
    });
    const float rh = S(26);
    const float bar_h = S(40);
    const float head_h = S(28);
    const float w = std::min(S(360), float(W) - S(16));
    const float maxh = float(H) - bar_h - S(60);
    const float full_h = std::min(maxh, head_h + std::max(rh, float(rooms.size()) * rh) + S(6));
    const float h = std::max(1.f, std::round(full_h * ek));  // the visible height; the bottom edge stays put
    FRect box{S(8), float(H) - bar_h - h - S(4), w, h};
    // everything is laid out for the full height and clipped to what's shown
    auto clip_to_box = [&](SDL_Rect r) {
      const int top = std::max(r.y, int(box.y)), bot = std::min(r.y + r.h, int(box.y + box.h));
      r.y = top;
      r.h = std::max(0, bot - top);
      return r;
    };
    const SDL_Rect box_clip = clip_to_box({int(box.x), int(box.y), int(box.w) + 1, int(box.h) + 1});
    SDL_SetRenderClipRect(ren, &box_clip);
    batch.rrect({box.x + S(2), box.y + S(4), box.w, box.h}, S(8), {0, 0, 0, 70});  // shadow
    batch.rrect(box, S(8), ui(Rgba{0x1c, 0x1c, 0x1c, 245}));
    batch.rring(box, S(8), std::max(1.f, S(1)), ui(Rgba{0x44, 0x44, 0x44, 255}));
    batch.rect(box.x + S(1), box.y + head_h - S(1), box.w - S(2), std::max(1.f, S(1)), ui(Rgba{0x3a, 0x3a, 0x3a, 255}));
    batch.flush(ren);
    const Rgba dim = ui(Rgba{0x99, 0x99, 0x99, 255});
    const float th = text.line_height(Font::Normal);
    text.draw(Font::Bold, "Rooms", box.x + S(10), box.y + (head_h - text.line_height(Font::Bold)) / 2, ui(kWhite));
    {
      const std::string n = std::to_string(rooms.size());
      text.draw(Font::Small, n, box.x + box.w - S(10) - text.measure(Font::Small, n).w,
                box.y + (head_h - text.line_height(Font::Small)) / 2, dim);
    }
    const float list_top = box.y + head_h, list_h = full_h - head_h - S(3);
    const float content = float(rooms.size()) * rh;
    if (in.wheel != 0 && box.contains(in.mx, in.my)) room_sc.target -= in.wheel * rh * 3;
    room_sc.target = std::clamp(room_sc.target, 0.f, std::max(0.f, content - list_h));
    room_sc.step(anim_dt);
    const float room_scroll = room_sc.pos;
    const SDL_Rect clip = clip_to_box({int(box.x), int(list_top), int(box.w), int(list_h)});
    SDL_SetRenderClipRect(ren, &clip);
    float y = list_top + S(2) - room_scroll;
    if (rooms.empty()) text.draw(Font::Normal, "Loading rooms...", box.x + S(10), y + (rh - th) / 2, dim);
    bool prev_lobby = !rooms.empty() && rooms.front()->settings.lobby;
    for (auto* r : rooms) {
      if (prev_lobby && !r->settings.lobby) {  // separate lobbies from user rooms
        batch.rect(box.x + S(8), y, box.w - S(16), std::max(1.f, S(1)), ui(Rgba{0x33, 0x33, 0x33, 255}));
        prev_lobby = false;
      }
      if (y + rh >= list_top && y <= list_top + list_h) {
        FRect row{box.x + S(3), y, box.w - S(6), rh};
        const bool cur = r->id == client.channel().id;
        const bool hov = hit(row, Popup) && row.y + rh / 2 >= list_top && row.y + rh / 2 <= list_top + list_h;
        const float hk = hover_k(src_hash(r->id) * 31ull + 4, hov);
        if (cur) batch.rrect(row, S(2), mix(acc_dim(0.22f), acc_dim(0.45f), hk));
        else if (hk > 0) batch.rrect(row, S(2), fade_in(acc_dim(0.45f), hk));
        // room color swatch (outer color as a ring when set)
        const Rgba c = hex_or(r->settings.color, {0x3b, 0x50, 0x54, 255});
        const float sw = S(12), sx = row.x + S(7), sy = row.y + (rh - sw) / 2;
        if (!r->settings.color2.empty()) {
          batch.rrect({sx - S(2), sy - S(2), sw + S(4), sw + S(4)}, S(3), hex_or(r->settings.color2, c));
        }
        batch.rrect({sx, sy, sw, sw}, S(2), c);
        batch.flush(ren);
        const int limit = r->settings.has_limit ? r->settings.limit : 20;
        std::string cnt = std::to_string(r->count) + "/" + std::to_string(limit);
        const float cw = text.measure(Font::Small, cnt).w;
        const bool full = limit > 0 && r->count >= limit;
        text.draw(Font::Small, cnt, row.x + row.w - S(8) - cw, row.y + (rh - text.line_height(Font::Small)) / 2,
                  full ? Rgba{0xff, 0x8a, 0x80, 255} : dim);
        const float nx = sx + sw + S(9);
        SDL_Rect nclip{int(nx), std::max(clip.y, int(row.y)), int(row.x + row.w - S(16) - cw - nx),
                       std::min(int(rh), clip.y + clip.h - int(row.y))};
        if (nclip.h > 0) {
          SDL_SetRenderClipRect(ren, &nclip);
          std::string label = r->id.empty() ? "(unnamed room)" : r->id;
          if (r->banned) label += "  (banned)";
          // like the site: hidden rooms in light blue (#8cf)
          const Rgba hidden_c = prefs.light_theme ? Rgba{0x1f, 0x6f, 0xb8, 255} : Rgba{0x88, 0xcc, 0xff, 255};
          const auto ls = text.draw(cur ? Font::Bold : Font::Normal, label, nx, row.y + (rh - th) / 2,
                                    r->banned ? dim : !r->settings.visible ? hidden_c : ui(kWhite));
          // like the site: icons for chat off / only the owner can play
          float ix = nx + ls.w + S(6);
          for (const SiteImg* im : {!r->settings.chat ? &img_nochat : nullptr,
                                    r->settings.crownsolo ? &img_crownsolo : nullptr}) {
            if (!im || !*im) continue;
            blit(*im, ix, row.y + (rh - S(im->h)) / 2);
            ix += S(im->w) + S(6);
          }
          SDL_SetRenderClipRect(ren, &clip);
        }
        if (clicked(row, Popup) && row.y + rh / 2 >= list_top) {
          client.set_channel(r->id);
          close_popups();
          SDL_SetRenderClipRect(ren, nullptr);
          return;
        }
      }
      y += rh;
    }
    batch.flush(ren);
    SDL_SetRenderClipRect(ren, nullptr);
    if (in.pressed && !box.contains(in.mx, in.my) && !in.consumed) {
      close_popups();
      in.consumed = true;
    }
  }

  void select_sound(const std::string& path, int bank, int program, bool preset) {
    if (path.empty()) {
      audio.select_builtin();
      cfg.set("sound", "builtin");
    } else {
      audio.select_sf2(path, bank, program);
      cfg.set("sound", path);
    }
    cfg.set("sound_preset", preset ? std::to_string(bank) + ":" + std::to_string(program) : "");
    if (opt.persist) cfg.save();
  }

  // ---- SoundFont drag and drop ----
  // Desktop: the file is used where it is. Browser: it's copied into /user (IndexedDB,
  // mounted by shell.html), so it's listed and remembered next time.
  static constexpr const char* kUserSfDir = "/user/soundfonts";
  bool drag_over = false;
  double drag_seen = 0;
  float drag_k = 0;
  std::vector<std::string> dropped_files;
  std::string drop_queued, drop_pending;  // to load (after the notice shows), loading
  uint64_t drop_queue_frame = 0;
  static std::string sf_label(const std::string& path) {
    std::string n = std::filesystem::path(path).filename().string();
    if (n.size() > 4 && (n.ends_with(".sf2") || n.ends_with(".SF2"))) n.resize(n.size() - 4);
    return n;
  }
  static bool is_sf2_file(const std::string& path) {  // RIFF....sfbk
    std::ifstream f(path, std::ios::binary);
    char h[12] = {};
    return f.read(h, 12) && std::memcmp(h, "RIFF", 4) == 0 && std::memcmp(h + 8, "sfbk", 4) == 0;
  }
  void process_drops() {
    if (kWeb && drag_over && Clock::ms() - drag_seen > 350) drag_over = false;  // browsers send no "left"
    if (!drop_queued.empty() && frames >= drop_queue_frame) {
      drop_pending = drop_queued;
      drop_queued.clear();
      select_sound(drop_pending, 0, 0, false);
    }
    if (dropped_files.empty()) return;
    std::vector<std::string> files;
    files.swap(dropped_files);
    std::string use, bad;
    int added = 0;
    for (auto& f : files) {
      const std::string name = std::filesystem::path(f).filename().string();
      if (!is_sf2_file(f)) {
        bad = name;
        continue;
      }
      std::string path = f;
#ifdef __EMSCRIPTEN__
      std::error_code ec;
      std::filesystem::create_directories(kUserSfDir, ec);
      const std::string dst = std::string(kUserSfDir) + "/" + name;
      if (std::filesystem::copy_file(f, dst, std::filesystem::copy_options::overwrite_existing, ec)) path = dst;
      std::filesystem::remove(f, ec);
#endif
      use = path;
      added++;
    }
    if (added) {
#ifdef __EMSCRIPTEN__
      web_fs_sync();
#endif
      sf_files = AudioOut::find_soundfonts();
      drop_queued = use;
      drop_queue_frame = frames + 2;  // let "Loading…" draw first (the browser build loads on this thread)
      std::string body = "Loading " + sf_label(use) + "…";
      if (added > 1) body = "Added " + std::to_string(added) + " SoundFonts. " + body;
      notify("SoundFont", body, 120000, "sf-drop", "#sound-btn");
    }
    if (!bad.empty())
      notify("Not a SoundFont", bad + " isn't a .sf2 file. Drop a SoundFont (.sf2) to play with it.", 6000,
             added ? "sf-drop-bad" : "sf-drop", "#sound-btn");
  }
  void check_drop_load() {
    if (drop_pending.empty() || audio.loading()) return;
    if (audio.sound_path() == drop_pending)
      notify("SoundFont", "Now playing " + sf_label(drop_pending) + (kWeb ? ". It's saved in this browser." : "."),
             5000, "sf-drop", "#sound-btn");
    else
      notify("Couldn't load the SoundFont", audio.error().empty() ? sf_label(drop_pending) : audio.error(), 8000,
             "sf-drop", "#sound-btn");
    drop_pending.clear();
  }
  void remove_user_sf(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
#ifdef __EMSCRIPTEN__
    web_fs_sync();
#endif
    if (audio.sound_path() == path) select_sound("", 0, 0, false);
    sf_files = AudioOut::find_soundfonts();
    notify("SoundFont", "Removed " + sf_label(path) + ".", 3000, "sf-drop", "#sound-btn");
  }
  void draw_drop_overlay() {
    drag_k += ((drag_over ? 1.f : 0.f) - drag_k) * std::min(1.f, anim_dt * 14.f);
    if (drag_k < 0.01f) return;
    const float k = drag_k;
    batch.rect(0, 0, float(W), float(H), Rgba{0, 0, 0, uint8_t(150 * k)});
    const float m = S(14);
    batch.outline({m, m, float(W) - 2 * m, float(H) - 2 * m}, std::max(2.f, S(2)), fade_in(acc(230), k));
    const char* title = "Drop a SoundFont to play with it";
    const char* sub = kWeb ? ".sf2 files are saved in this browser for next time" : ".sf2 files are opened from where they are";
    const auto ts = text.measure(Font::Bold, title), ss = text.measure(Font::Small, sub);
    const float cw = std::max(ts.w, ss.w) + S(48), ch = ts.h + ss.h + S(38);
    FRect card{(float(W) - cw) / 2, (float(H) - ch) / 2 + (1 - k) * S(10), cw, ch};
    batch.rrect(card, S(6), ui(Rgba{0x1c, 0x1c, 0x1c, uint8_t(245 * k)}));
    batch.rring(card, S(6), std::max(1.f, S(1)), fade_in(acc(230), k));
    batch.flush(ren);
    text.draw(Font::Bold, title, card.x + (cw - ts.w) / 2, card.y + S(15), fade_in(ui(kWhite), k));
    text.draw(Font::Small, sub, card.x + (cw - ss.w) / 2, card.y + S(15) + ts.h + S(8),
              fade_in(ui(Rgba{0xaa, 0xaa, 0xaa, 255}), k));
  }

  void draw_sound_list() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    if (!sound_list_open || !audio.is_open()) return;
    struct Row {
      std::string label, path;
      int kind = 0;  // 0 built-in, 1 file, 2 preset of the current file
      int bank = 0, program = 0;
      bool current = false;
    };
    std::vector<Row> rows;
    rows.push_back({"Built-in piano (synthesized)", "", 0, 0, 0, audio.sound_path().empty()});
    std::vector<std::string> files = sf_files;
    if (!audio.sound_path().empty() && std::find(files.begin(), files.end(), audio.sound_path()) == files.end())
      files.insert(files.begin(), audio.sound_path());
    const SoundFont* cur = audio.font();
    for (auto& f : files) {
      auto slash = f.find_last_of('/');
      std::string label = f.substr(slash == std::string::npos ? 0 : slash + 1);
      if (label.size() > 4) label.resize(label.size() - 4);  // ".sf2"
      const bool is_cur = f == audio.sound_path();
      rows.push_back({label, f, 1, 0, 0, is_cur && !(cur && cur->presets().size() > 1)});
      if (is_cur && cur && cur->presets().size() > 1) {
        for (auto& pr : cur->presets()) {
          char num[16];
          std::snprintf(num, sizeof num, "%03d:%03d  ", pr.bank, pr.program);
          rows.push_back({num + pr.name, f, 2, pr.bank, pr.program,
                          pr.bank == audio.sound_bank() && pr.program == audio.sound_program()});
        }
      }
    }
    const float rh = S(26), bar_h = S(40), head_h = S(34);
    const std::string hint = kWeb ? "Drop .sf2 files on the page to add them"
                                  : "Drop a .sf2 on the window, or add files to ~/.local/share/vibempp/soundfonts";
    const bool err = !audio.error().empty();
    const float w = std::min(S(380), float(W) - S(16));
    const int hint_wrap = int(w - S(20));
    const float foot_h = text.measure(Font::Small, hint, hint_wrap).h + S(8) + (err ? S(18) : 0);
    const float list_full = float(rows.size()) * rh;
    const float h = std::min(float(H) - bar_h - S(60), head_h + list_full + foot_h + S(4));
    FRect box{std::clamp(sound_anchor_x, S(8), std::max(S(8), float(W) - w - S(8))),
              float(H) - bar_h - h - S(4) + (1 - appear(sound_open_t)) * S(14), w, h};
    batch.rrect({box.x + S(2), box.y + S(4), box.w, box.h}, S(8), {0, 0, 0, 70});  // shadow
    batch.rrect(box, S(8), ui(Rgba{0x1c, 0x1c, 0x1c, 245}));
    batch.rring(box, S(8), std::max(1.f, S(1)), ui(Rgba{0x44, 0x44, 0x44, 255}));
    batch.rect(box.x + S(1), box.y + head_h - S(1), box.w - S(2), std::max(1.f, S(1)), ui(Rgba{0x3a, 0x3a, 0x3a, 255}));
    batch.flush(ren);
    text.draw(Font::Bold, audio.loading() ? "Sounds (loading…)" : "Sounds", box.x + S(10),
              box.y + (head_h - text.line_height(Font::Bold)) / 2, ui(kWhite));
    {
      const float tw = S(110);
      volume_control(box.x + box.w - S(10) - volume_control_w(tw), box.y + head_h / 2, tw, Popup, 2);
    }
    const float list_top = box.y + head_h, list_h = h - head_h - foot_h - S(2);
    if (in.wheel != 0 && box.contains(in.mx, in.my)) sound_sc.target -= in.wheel * rh * 3;
    sound_sc.target = std::clamp(sound_sc.target, 0.f, std::max(0.f, list_full - list_h));
    sound_sc.step(anim_dt);
    SDL_Rect clip{int(box.x), int(list_top), int(box.w), int(list_h)};
    SDL_SetRenderClipRect(ren, &clip);
    float y = list_top + S(2) - sound_sc.pos;
    const float th = text.line_height(Font::Normal);
    for (auto& r : rows) {
      if (y + rh >= list_top && y <= list_top + list_h) {
        FRect row{box.x + S(3), y, box.w - S(6), rh};
        const bool in_view = row.y + rh / 2 >= list_top && row.y + rh / 2 <= list_top + list_h;
        const bool hov = hit(row, Popup) && in_view;
        const float hk = hover_k(src_hash(r.label) * 31ull + uint64_t(r.program) * 7ull + uint64_t(r.kind) + 5, hov);
        if (r.current || hk > 0) {
          batch.rrect(row, S(2), r.current ? mix(acc_dim(0.22f), acc_dim(0.45f), hk) : fade_in(acc_dim(0.45f), hk));
          batch.flush(ren);
        }
        const float tx = row.x + (r.kind == 2 ? S(28) : S(10));
        if (r.current) text.draw(Font::Normal, "✓", row.x + row.w - S(22), row.y + (rh - th) / 2, {0x8f, 0xd0, 0xff, 255});
        text.draw(r.current ? Font::Bold : Font::Normal, r.label, tx, row.y + (rh - th) / 2,
                  r.kind == 2 && !r.current ? ui(Rgba{0xcc, 0xcc, 0xcc, 255}) : ui(kWhite));
        // files dropped into the browser build can be removed again
        const bool removable = kWeb && r.kind == 1 && r.path.starts_with(std::string(kUserSfDir) + "/");
        bool removed = false;
        if (removable && (hov || hk > 0)) {
          const FRect xr{row.x + row.w - S(50), row.y, S(24), rh};
          const bool xh = in_view && hit(xr, Popup);
          text.draw(Font::Normal, "×", xr.x + (xr.w - text.measure(Font::Normal, "×").w) / 2, row.y + (rh - th) / 2,
                    xh ? Rgba{0xff, 0x8a, 0x80, 255} : fade_in(ui(Rgba{0xaa, 0xaa, 0xaa, 255}), hk));
          if (xh && clicked(xr, Popup)) {
            remove_user_sf(r.path);
            removed = true;
          }
        }
        if (!removed && in_view && clicked(row, Popup)) select_sound(r.path, r.bank, r.program, r.kind == 2);
      }
      y += rh;
    }
    SDL_SetRenderClipRect(ren, nullptr);
    float fy = box.y + box.h - foot_h;
    if (err) {
      text.draw(Font::Small, "Error: " + audio.error(), box.x + S(10), fy + S(2), {0xff, 0x8a, 0x80, 255});
      fy += S(18);
    }
    text.draw(Font::Small, hint, box.x + S(10), fy + S(3), ui(Rgba{0x80, 0x80, 0x80, 255}), hint_wrap);
    if (in.pressed && !box.contains(in.mx, in.my) && !in.consumed) {
      close_popups();
      in.consumed = true;
    }
  }

  void draw_more_menu() {
    if (!more_open) return;
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);
    const float rh = S(28), pad = S(4), bar_h = S(40);
    float w = S(200);
    for (auto& it : more_items)
      w = std::max(w, text.measure(Font::Normal, it.label).w + S(28) + (bar_icon(it) ? S(21) : 0));
    w = std::min(w, float(W) - S(16));
    const float h = pad * 2 + rh * float(more_items.size()) + (more_has_volume ? S(36) : 0);
    FRect box{std::clamp(more_rect.x + more_rect.w - w, S(8), std::max(S(8), float(W) - w - S(8))),
              float(H) - bar_h - h - S(4) + (1 - appear(more_open_t)) * S(10), w, h};
    batch.rrect({box.x + S(2), box.y + S(4), box.w, box.h}, S(8), {0, 0, 0, 70});  // shadow
    batch.rrect(box, S(8), ui(Rgba{0x1c, 0x1c, 0x1c, 245}));
    batch.rring(box, S(8), std::max(1.f, S(1)), ui(Rgba{0x44, 0x44, 0x44, 255}));
    batch.flush(ren);
    float y = box.y + pad;
    if (more_has_volume) {
      const float tw = std::max(S(50), w - S(20) - volume_control_w(0));
      volume_control(box.x + S(10), y + S(18), tw, Popup, 3);
      y += S(36);
    }
    const float th = text.line_height(Font::Normal);
    for (size_t i = 0; i < more_items.size(); i++) {
      auto& it = more_items[i];
      FRect row{box.x + S(3), y, box.w - S(6), rh};
      const bool hov = it.enabled && hit(row, Popup);
      const float hk = hover_k(src_hash(it.label) * 31ull + 16, hov);
      if (it.active) batch.rrect(row, S(2), acc_dim(0.3f));
      if (hk > 0) batch.rrect(row, S(2), fade_in(acc_dim(0.5f), hk));
      batch.flush(ren);
      float lx = row.x + S(9);
      if (const SiteImg* ic = bar_icon(it)) {
        blit(*ic, std::round(lx), std::round(row.y + (rh - S(16)) / 2), 1, it.enabled ? 1.f : 0.45f);
        lx += S(21);
      }
      text.draw(Font::Normal, it.label, lx, row.y + (rh - th) / 2,
                it.enabled ? ui(kWhite) : ui(Rgba{0x77, 0x77, 0x77, 255}));
      if (hov && in.pressed && !in.consumed) {
        in.consumed = true;
        more_open = false;
        auto act = it.act;  // the list is rebuilt next frame
        act(more_rect.x);
        return;
      }
      y += rh;
    }
    if (in.pressed && !box.contains(in.mx, in.my) && !in.consumed) {
      more_open = false;
      in.consumed = !more_rect.contains(in.mx, in.my) || true;
    }
  }

  void open_modal(Modal m) {
    modal = m;
    menu_participant.clear();
    const auto& st = client.channel().settings;
    switch (m) {
      case Modal::NewRoom:
        f_room_name.clear();
        f_visible = true;
        set_focus(&f_room_name);
        break;
      case Modal::RoomSettings:
        f_visible = st.visible;
        f_chat = st.chat;
        f_crownsolo = st.crownsolo;
        f_nocuss = st.no_cussing;
        f_color = st.color;
        f_color2 = st.color2;
        f_limit = std::to_string(st.has_limit ? st.limit : 50);
        set_focus(nullptr);
        break;
      case Modal::Settings:
        f_url = client.options().url;
        f_token = client.options().token;
        set_focus(nullptr);
        settings_sc.reset();
        settings_tab_t = -1e9;
        tab_ind_w.reset();
        break;
      case Modal::UserSettings: {
        const Participant* me = client.own();
        f_name = me ? me->name : "";
        f_color = me ? me->color_hex : local_color;
        set_focus(&f_name);
        break;
      }
      case Modal::SiteBan:
        f_ban_id.clear();
        ban_reason = 0;
        f_ban_reason = kBanReasons[0].first;
        f_ban_dur = "5";
        ban_unit = 2;
        f_ban_note.clear();
        ban_error.clear();
        ban_list_open = false;
        set_focus(nullptr);
        break;
      case Modal::Prompt: break;  // set up by ask()
      case Modal::Login:
        f_url = client.options().url;
        f_token = client.options().token;
        f_show_token = false;
        f_remember = remember_token;
        set_focus(&f_token);
        break;
      default: break;
    }
  }

  // Like the site: join a fresh hidden room "Room<12 digits>" and offer an
  // invite link.
  void play_alone() {
    std::uniform_int_distribution<long long> d(0, 999999999999LL);
    const std::string room = "Room" + std::to_string(d(rng));
    client.create_channel(room, false);  // the server picks the room's color
    std::string link = room;
    const std::string& url = client.options().url;
    if (url.find("multiplayerpiano.net") != std::string::npos) {
      std::string enc;
      for (unsigned char c : room) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') enc += char(c);
        else {
          char b[4];
          std::snprintf(b, sizeof b, "%%%02X", c);
          enc += b;
        }
      }
      link = "https://multiplayerpiano.net/?c=" + enc;
    }
    notify("Playing alone",
           "You are playing alone in a room by yourself, but you can always invite friends by sending them the "
           "link.\n\n" + link,
           25000, "share");
  }

  void login_offline() {
    auto o = client.options();
    o.url = f_url;
    client.set_options(o);  // remembered for "Go Online"
    modal = Modal::None;
    set_focus(nullptr);
    client.add_system_line("Playing offline. Press \"Go Online\" to connect.");
  }

  // Like the site's prompt()/confirm(): def == nullptr makes it a yes/no question.
  void ask(std::string title, std::string body, const char* def, std::function<void(const std::string&)> ok) {
    open_modal(Modal::Prompt);
    prompt_title = std::move(title);
    prompt_text = std::move(body);
    prompt_field = def != nullptr;
    f_prompt = def ? def : "";
    prompt_ok = std::move(ok);
    if (prompt_field) {
      set_focus(&f_prompt);
      edit.select_all(f_prompt);
    } else {
      set_focus(nullptr);
    }
  }

  void draw_siteban_body(float x, float y, float fw, float fh, Rgba dark) {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    // a click while the reason list is open belongs to the list (drawn last, on top)
    if (ban_list_open && in.pressed && !in.consumed) {
      if (!ban_list_rect.contains(in.mx, in.my)) {
        ban_list_open = false;
        if (!ban_select_rect.contains(in.mx, in.my)) in.consumed = true;
        else in.consumed = true;
      }
    }
    auto label = [&](std::string_view t) {
      text.draw(Font::Normal, t, x, y, dark);
      y += S(18);
    };
    text.draw(Font::Large, "Site Ban", x, y, dark);
    y += S(30);
    label("User ID");
    field({x, y, fw, fh}, f_ban_id, ModalL, false, "User's ID");
    y += fh + S(8);
    label("Reason");
    ban_select_rect = {x, y, fw, fh};
    {
      const bool h = hit(ban_select_rect, ModalL) && !ban_list_open;
      batch.rrect(ban_select_rect, S(3), mix(ui(Rgba{0x2a, 0x2a, 0x2a, 255}), ui(Rgba{0x3a, 0x3a, 0x3a, 255}), hover_k(ban_select_rect, h, 6)));
      batch.rring(ban_select_rect, S(3), std::max(1.f, S(1)), ui(Rgba{0x66, 0x66, 0x66, 255}));
      batch.flush(ren);
      const auto lh = text.line_height(Font::Normal);
      text.draw(Font::Normal, std::string(kBanReasons[ban_reason].second) + "", x + S(6), y + (fh - lh) / 2, dark,
                int(fw - S(30)));
      text.draw(Font::Normal, "▾", x + fw - S(16), y + (fh - lh) / 2, dark);
      if (!ban_list_open && clicked(ban_select_rect, ModalL)) ban_list_open = true;
    }
    y += fh + S(4);
    const bool custom_ok = client.has_permission("siteBanAnyReason");
    if (ban_reason == kBanCustom) field({x, y, fw, fh}, f_ban_reason, ModalL, false, "Ban reason...");
    else text.draw(Font::Small, kBanReasons[ban_reason].first, x + S(2), y + S(4), ui(Rgba{0xaa, 0xaa, 0xaa, 255}), int(fw));
    (void)custom_ok;
    y += fh + S(8);
    label("Duration");
    const bool perm = ban_unit == kBanPermanent;
    if (!perm) field({x, y, S(56), fh}, f_ban_dur, ModalL);
    else text.draw(Font::Normal, "—", x + S(22), y + S(3), ui(Rgba{0xaa, 0xaa, 0xaa, 255}));
    {
      float ux = x + S(62);
      const float uw = (fw - S(62) - S(2) * 7) / 8;
      for (int u = 0; u < 8; u++) {
        FRect ur{ux, y, uw, fh};
        const bool act = ban_unit == u;
        const bool h = hit(ur, ModalL);
        batch.rrect(ur, S(3), act ? acc() : mix(ui(Rgba{0x2e, 0x2e, 0x2e, 255}), ui(Rgba{0x44, 0x44, 0x44, 255}), hover_k(ur, h, 7)));
        batch.flush(ren);
        const auto ts = text.measure(Font::Small, kBanUnits[u]);
        text.draw(Font::Small, kBanUnits[u], ur.x + (uw - ts.w) / 2, ur.y + (fh - ts.h) / 2, act ? ui(kWhite) : dark);
        if (clicked(ur, ModalL)) ban_unit = u;
        ux += uw + S(2);
      }
    }
    y += fh + S(8);
    label("Note");
    field({x, y, fw, fh}, f_ban_note, ModalL, false, "Optional note for staff...");
    y += fh + S(6);
    if (!ban_error.empty()) text.draw(Font::Normal, ban_error, x, y, {0xd0, 0x20, 0x20, 255}, int(fw));
  }

  void draw_ban_reason_list() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    if (!ban_list_open) return;
    const bool custom_ok = client.has_permission("siteBanAnyReason");
    const float rh = S(20);
    const int n = int(std::size(kBanReasons));
    FRect r{ban_select_rect.x, ban_select_rect.y + ban_select_rect.h + S(2), ban_select_rect.w, rh * float(n) + S(4)};
    r.y = std::clamp(r.y, S(4), std::max(S(4), float(H) - r.h - S(4)));
    ban_list_rect = r;
    batch.rrect(r, S(4), ui(Rgba{0x24, 0x24, 0x26, 250}));
    batch.rring(r, S(4), std::max(1.f, S(1)), ui(Rgba{0x66, 0x66, 0x66, 255}));
    batch.flush(ren);
    for (int i = 0; i < n; i++) {
      FRect row{r.x + S(2), r.y + S(2) + rh * float(i), r.w - S(4), rh};
      const bool enabled = i != kBanCustom || custom_ok;
      const bool h = enabled && row.contains(in.mx, in.my);
      const float hk = hover_k(row, h, 13);
      if (hk > 0 || i == ban_reason) {
        batch.rect(row.x, row.y, row.w, row.h, i == ban_reason ? mix(acc_dim(0.3f), acc(), hk) : fade_in(acc(), hk));
        batch.flush(ren);
      }
      text.draw(Font::Normal, kBanReasons[i].second, row.x + S(6), row.y + (rh - text.line_height(Font::Normal)) / 2,
                !enabled ? ui(Rgba{0x77, 0x77, 0x77, 255}) : h ? ui(kWhite) : ui(Rgba{0xdd, 0xdd, 0xdd, 255}));
      if (h && in.pressed && !in.consumed) {
        in.consumed = true;
        ban_reason = i;
        f_ban_reason = i == kBanCustom ? "" : kBanReasons[i].first;
        ban_list_open = false;
        if (i == kBanCustom) set_focus(&f_ban_reason);
      }
    }
    if (in.pressed && !in.consumed && r.contains(in.mx, in.my)) in.consumed = true;
  }

  void submit_modal() {
    if (modal == Modal::Antibot) return;  // Enter doesn't agree for you
    switch (modal) {
      case Modal::NewRoom:
        if (!f_room_name.empty()) {
          client.create_channel(f_room_name, f_visible);
        }
        break;
      case Modal::RoomSettings: {
        ChannelSettings set = client.channel().settings;
        set.visible = f_visible;
        set.chat = f_chat;
        set.crownsolo = f_crownsolo;
        set.no_cussing = f_nocuss;
        Rgba tmp;
        if (parse_hex_color(f_color, tmp)) set.color = to_hex(tmp);
        set.color2 = parse_hex_color(f_color2, tmp) ? to_hex(tmp) : "";
        set.limit = std::clamp(std::atoi(f_limit.c_str()), 0, 99);
        set.has_limit = true;
        client.set_channel_settings(set);
        break;
      }
      case Modal::UserSettings: {
        Rgba c;
        const bool color_ok = parse_hex_color(f_color, c);
        const Participant* me = client.own();
        if (client.online() && me) {
          const std::string name = f_name != me->name ? f_name : "";
          const std::string color = color_ok && to_hex(c) != me->color_hex ? to_hex(c) : "";
          if (!name.empty() || !color.empty()) client.set_user(name, color);
        }
        if (color_ok) local_color = to_hex(c);
        break;
      }
      case Modal::Prompt: {
        auto ok = std::move(prompt_ok);
        const std::string v = f_prompt;
        modal = Modal::None;
        set_focus(nullptr);
        if (ok) ok(v);
        return;
      }
      case Modal::SiteBan: {
        auto fail = [&](std::string e) { ban_error = std::move(e); };
        const bool any_dur = client.has_permission("siteBanAnyDuration");
        int64_t dur = -1;
        if (ban_unit == kBanPermanent) {
          if (!any_dur) return fail("You don't have permission to ban longer than 1 month.");
        } else {
          char* end = nullptr;
          const double n = std::strtod(f_ban_dur.c_str(), &end);
          if (end == f_ban_dur.c_str() || !std::isfinite(n) || n < 0) return fail("Invalid duration.");
          const double ms = n * double(kBanUnitMs[ban_unit]);
          if (ms > 2592000000.0 && !any_dur) return fail("You don't have permission to ban longer than 1 month.");
          dur = int64_t(ms);
        }
        const std::string reason = ban_reason == kBanCustom ? f_ban_reason : kBanReasons[ban_reason].first;
        if (reason.empty()) return fail("Please provide a reason.");
        if (f_ban_id.empty()) return fail("Please provide a user ID.");
        client.siteban(f_ban_id, dur, reason, f_ban_note);
        break;
      }
      case Modal::Settings: {
        save_prefs();
        if (opt.persist) cfg.save();
        if (f_url != client.options().url || f_token != client.options().token) {
          auto o = client.options();
          o.url = f_url;
          o.token = f_token;
          cfg.set("url", f_url);
          cfg.set("token", f_token);
          if (opt.persist) cfg.save();
          client.connect(o);
        }
        break;
      }
      case Modal::Login: {
        auto trim = [](std::string v) {
          const auto b = v.find_first_not_of(" \t\r\n\"'");
          const auto e = v.find_last_not_of(" \t\r\n\"'");
          return b == std::string::npos ? std::string() : v.substr(b, e - b + 1);
        };
        f_token = trim(f_token);  // pasted from devtools: often quoted
        f_url = trim(f_url);
        auto o = client.options();
        o.url = f_url;
        o.token = f_token;
        remember_token = f_remember;
        cfg.set("url", f_url);
        cfg.set("token", f_remember ? f_token : "");
        if (opt.persist) cfg.save();
        if (is_mppnet(o.url) && !antibot_acked()) {  // agree first, then come back here
          require_ack(o.url, [this] { submit_modal(); });
          return;
        }
        client.add_system_line(f_token.empty() ? "Connecting without a token..." : "Connecting with your token...");
        client.connect(o);
        break;
      }
      default: break;
    }
    modal = Modal::None;
    set_focus(nullptr);
  }

  void draw_login() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    const float ap = appear(modal_open_t, 180);
    batch.rect(0, 0, float(W), float(H), {0, 0, 0, uint8_t(150 * ap)});
    const float mw = std::min(S(440), float(W) - S(20));
    const float fw = mw - S(32), fh = S(24);
    const char* help =
        "On multiplayerpiano.net, open the browser console (F12) and run localStorage.token, "
        "then paste the result here. Leave it empty to connect without one.";
    const float help_h = text.measure(Font::Small, help, int(fw)).h;
    const float mh = S(258) + help_h + S(36) + (discord_status.empty() ? 0 : S(18));
    FRect box{(float(W) - mw) / 2, (float(H) - mh) / 2 + (1 - ap) * S(20), mw, mh};
    batch.rrect({box.x + S(3), box.y + S(5), box.w, box.h}, S(10), {0, 0, 0, uint8_t(80 * ap)});  // shadow
    batch.rrect(box, S(10), ui(Rgba{0x1c, 0x1c, 0x1e, 222}));  // translucent: the room shows through
    batch.rring(box, S(10), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, 40}));
    batch.flush(ren);
    const Rgba dark = ui(Rgba{0xee, 0xee, 0xee, 255}), grey = ui(Rgba{0xaa, 0xaa, 0xaa, 255});
    float x = box.x + S(16), y = box.y + S(14);
    text.draw(Font::Large, "Log in", x, y, dark);
    y += S(32);
    if (!kWeb) {  // like the site's "Log in with Discord" (needs a local listener: not on the web)
      const FRect db{x, y, fw, S(28)};
      if (discord_waiting) {
        if (button(db, "Cancel Discord login", ModalL)) cancel_discord_login();
      } else if (button(db, "Log in with Discord", ModalL, true, false)) {
        start_discord_login();
      }
      y += S(36);
      if (!discord_status.empty()) {
        text.draw(Font::Small, discord_status, x, y - S(4), discord_waiting ? acc_text() : Rgba{0xff, 0x8a, 0x80, 255});
        y += S(18);
      }
    }
    text.draw(Font::Small, help, x, y, grey, int(fw));
    y += help_h + S(10);
    text.draw(Font::Normal, "Token", x, y, dark);
    y += S(18);
    const float pbw = S(56);
    field({x, y, fw - pbw - S(6), fh}, f_token, ModalL, !f_show_token, "(none)");
    if (button({x + fw - pbw, y, pbw, fh}, "Paste", ModalL)) {
#ifdef __EMSCRIPTEN__
      f_token.clear();
      set_focus(&f_token);
      edit.caret = edit.anchor = 0;
      web_clipboard_request();  // arrives through vibempp_paste into the focused field
#endif
      if (char* clip = kWeb ? nullptr : SDL_GetClipboardText()) {
        f_token = clip;
        SDL_free(clip);
      }
    }
    y += fh + S(8);
    checkbox(x, y, "Show token", f_show_token, ModalL);
    checkbox(x + fw / 2, y, "Remember token", f_remember, ModalL);
    y += S(26);
    text.draw(Font::Normal, "Server", x, y, dark);
    y += S(18);
    field({x, y, fw, fh}, f_url, ModalL, false, "wss://backend.multiplayerpiano.net");
    y += fh + S(6);
    text.draw(Font::Small, "Enter: connect · Esc: play offline", x, y, grey);

    const float bw = S(96), bh = S(28);
    const float by = box.y + box.h - bh - S(12);
    if (button({box.x + box.w - bw - S(12), by, bw, bh}, "Connect", ModalL, !f_url.empty(), true)) submit_modal();
    if (button({box.x + box.w - 2 * bw - S(20), by, bw, bh}, "Offline", ModalL)) login_offline();
    if (in.pressed && !in.consumed) in.consumed = true;  // not dismissed by clicking outside
  }

  // ---- Settings: the site's tabbed Client Settings, plus our own tabs ----
  static constexpr const char* kSettingsTabs[] = {"Chat",  "Piano",      "MIDI", "Audio", "Performance",
                                                  "Misc", "Appearance", "Hats", "Account"};

  void draw_settings() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    const float ap = appear(modal_open_t, 220);
    batch.rect(0, 0, float(W), float(H), {0, 0, 0, uint8_t(130 * ap)});
    const float mw = std::min(S(580), float(W) - S(20)), mh = std::min(S(440), float(H) - S(20));
    FRect box{(float(W) - mw) / 2, (float(H) - mh) / 2 + (1 - ap) * S(24), mw, mh};
    const Rgba panel = ui(Rgba{0x30, 0x30, 0x32, 170}), dimtxt = ui(Rgba{0xa8, 0xa8, 0xa8, 255}), accent = acc();
    batch.rrect({box.x + S(3), box.y + S(5), box.w, box.h}, S(10), {0, 0, 0, uint8_t(80 * ap)});  // shadow
    batch.rrect(box, S(10), ui(Rgba{0x18, 0x18, 0x1a, 215}));  // translucent: the room shows through
    batch.rring(box, S(10), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, 40}));
    batch.flush(ren);
    text.draw(Font::Large, "Settings", box.x + S(16), box.y + S(12), ui(kWhite));
    {  // close
      FRect xb{box.x + box.w - S(36), box.y + S(8), S(28), S(28)};
      const bool xh = hit(xb, ModalL);
      if (xh) batch.rrect(xb, S(4), ui(Rgba{0xff, 0xff, 0xff, 25}));
      batch.flush(ren);
      const auto xs = text.measure(Font::Large, "✕");
      text.draw(Font::Large, "✕", xb.x + (xb.w - xs.w) / 2, xb.y + (xb.h - xs.h) / 2,
                xh ? Rgba{0xff, 0x66, 0x66, 255} : Rgba{0xdd, 0x55, 0x55, 255});
      if (clicked(xb, ModalL)) {
        close_settings(false);
        return;
      }
    }
    // tabs: rounded tops; the active one joins the content panel below it
    const float tab_y = box.y + S(46), tab_h = S(30);
    const FRect content{box.x + S(12), tab_y + tab_h, box.w - S(24), box.y + box.h - S(54) - (tab_y + tab_h)};
    const float tab_inset = S(8);  // tabs start a little in from the panel's corner
    float tx = box.x + S(12) + tab_inset;
    const int ntabs = int(std::size(kSettingsTabs));
    std::vector<FRect> tabs;
    float total_w = 0;
    for (int i = 0; i < ntabs; i++) total_w += text.measure(Font::Normal, kSettingsTabs[i]).w + S(24) + S(3);
    const float squeeze = std::min(1.f, (content.w - 2 * tab_inset + S(3)) / total_w);
    for (int i = 0; i < ntabs; i++) {
      const float w = (text.measure(Font::Normal, kSettingsTabs[i]).w + S(24)) * squeeze;
      tabs.push_back({tx, tab_y, w, tab_h});
      tx += w + S(3) * squeeze;
    }
    // tab backgrounds are clipped at the panel's top edge so translucent layers don't overlap
    SDL_Rect tclip{int(box.x), int(tab_y), int(box.w), int(content.y - tab_y)};
    SDL_SetRenderClipRect(ren, &tclip);
    for (int i = 0; i < ntabs; i++) {
      const FRect& r = tabs[size_t(i)];
      const bool act = i == settings_tab, h = hit(r, ModalL);
      const Rgba bg = act ? panel : mix(ui(Rgba{0x08, 0x08, 0x08, 120}), ui(Rgba{0x40, 0x40, 0x42, 140}), hover_k(r, h, 8));
      // every tab rounded and on one top line, so the sliding accent (under the
      // labels) lines up with each tab it passes; the active one joins the panel
      batch.rrect({r.x, r.y, r.w, r.h + S(6)}, S(6), bg);  // bottom hidden under the panel
      if (clicked(r, ModalL) && !act) {
        settings_prev_tab = settings_tab;
        settings_tab = i;
        settings_tab_t = now_ms;
        settings_sc.reset();
        set_focus(nullptr);
      }
    }
    batch.flush(ren);
    SDL_SetRenderClipRect(ren, nullptr);
    batch.rrect(content, S(6), panel);
    batch.flush(ren);
    for (int i = 0; i < ntabs; i++) {
      const FRect& r = tabs[size_t(i)];
      const bool act = i == settings_tab;
      // one line in the regular face (the widths were measured with it); the
      // active tab is marked by its accent bar and brighter text
      const auto ts = text.measure(Font::Normal, kSettingsTabs[i]);
      ClipScope cs(ren, {int(r.x), int(r.y), int(r.w), int(r.h)});
      text.draw(Font::Normal, kSettingsTabs[i], r.x + std::max(0.f, (r.w - ts.w) / 2), r.y + (r.h - ts.h) / 2 - S(2),
                act ? ui(kWhite) : dimtxt);
    }
    // sliding accent under the active tab's text
    const FRect& at = tabs[size_t(settings_tab)];
    tab_ind_x.target = at.x + S(6);
    tab_ind_w.target = at.w - S(12);
    if (tab_ind_w.pos == 0) tab_ind_x.pos = tab_ind_x.target, tab_ind_w.pos = tab_ind_w.target;
    tab_ind_x.step(anim_dt);
    tab_ind_w.step(anim_dt);
    batch.rrect({tab_ind_x.pos, tab_y + tab_h - S(6), tab_ind_w.pos, S(3)}, S(1.5f), accent);
    batch.flush(ren);

    // content: slides in from the side of the previous tab, and fades in
    const float ct = appear(settings_tab_t, 240);
    const float dir = settings_tab > settings_prev_tab ? 1.f : -1.f;
    const float ox = (1 - ct) * S(28) * dir;
    const float ca = 0.25f + 0.75f * ct;
    SDL_Rect clip{int(content.x), int(content.y), int(content.w), int(content.h)};
    SDL_SetRenderClipRect(ren, &clip);
    const bool over = content.contains(in.mx, in.my);
    if (over && in.wheel != 0) settings_sc.target -= in.wheel * S(50);
    float y = content.y + S(10) - settings_sc.pos;
    const float x0 = content.x + S(16) + ox, x1 = content.x + content.w - S(16) + ox;
    auto fade = [&](Rgba c) {  // the panel's fade, on top of the color's own alpha
      c.a = uint8_t(float(c.a) * std::clamp(ca, 0.f, 1.f));
      return c;
    };
    const bool row_input_ok = over && top_layer == ModalL;
    auto section = [&](std::string_view t) {
      y += S(4);
      text.draw(Font::Small, t, x0, y, fade(acc_text()));
      y += text.line_height(Font::Small) + S(4);
    };
    // a row: label (+ optional hint below), control on the right
    auto toggle = [&](std::string_view label, bool& v, std::string_view hint = {}) {
      const float lh = text.line_height(Font::Normal), hh = hint.empty() ? 0 : text.line_height(Font::Small);
      const float rh = std::max(S(30), lh + hh + S(12));
      FRect row{content.x + S(6), y, content.w - S(12), rh};
      const bool h = row_input_ok && row.contains(in.mx, in.my);
      if (h) {
        batch.rrect(row, S(4), ui(Rgba{0xff, 0xff, 0xff, 12}));
        batch.flush(ren);
      }
      text.draw(Font::Normal, label, x0, y + (rh - lh - hh) / 2, fade(ui(kWhite)));
      if (hh) text.draw(Font::Small, hint, x0, y + (rh - lh - hh) / 2 + lh, fade(dimtxt));
      // switch
      const float sw = S(36), sh = S(20);
      FRect sr{x1 - sw, y + (rh - sh) / 2, sw, sh};
      float& k = switch_anim.try_emplace(&v, v ? 1.f : 0.f).first->second;
      k += ((v ? 1.f : 0.f) - k) * (1 - std::exp(-anim_dt * 18));
      const Rgba off = ui(Rgba{0x55, 0x55, 0x55, 255}), on = acc();
      auto l = [k](uint8_t a, uint8_t b) { return uint8_t(std::lround(a + (b - a) * k)); };
      batch.rrect(sr, sh / 2, fade({l(off.r, on.r), l(off.g, on.g), l(off.b, on.b), 255}));
      const float kr = sh / 2 - S(2.5f);
      batch.rrect({sr.x + S(2.5f) + k * (sw - sh), sr.y + S(2.5f), 2 * kr, 2 * kr}, kr, fade(kWhite));  // knob stays white
      batch.flush(ren);
      bool changed = false;
      if (h && in.pressed && !in.consumed) {
        in.consumed = true;
        v = !v;
        changed = true;
      }
      y += rh;
      return changed;
    };
    // segmented choice
    auto choice = [&](std::string_view label, const std::vector<std::string>& opts, int& idx) {
      const float rh = S(34), lh = text.line_height(Font::Normal);
      text.draw(Font::Normal, label, x0, y + (rh - lh) / 2, fade(ui(kWhite)));
      float w = 0;
      for (auto& o : opts) w += text.measure(Font::Small, o).w + S(16);
      float cx = x1 - w;
      bool changed = false;
      batch.rrect({cx - S(2), y + S(5) - S(2), w + S(4), rh - S(10) + S(4)}, S(5), fade(ui(Rgba{0x1a, 0x1a, 0x1a, 255})));
      batch.flush(ren);
      for (int i = 0; i < int(opts.size()); i++) {
        const float ow = text.measure(Font::Small, opts[size_t(i)]).w + S(16);
        FRect r{cx, y + S(5), ow, rh - S(10)};
        const bool act = i == idx, h = row_input_ok && r.contains(in.mx, in.my);
        if (act || h) {
          batch.rrect(r, S(4), fade(act ? acc() : ui(Rgba{0x3a, 0x3a, 0x3a, 255})));
          batch.flush(ren);
        }
        text.draw(Font::Small, opts[size_t(i)], r.x + S(8), r.y + (r.h - text.line_height(Font::Small)) / 2,
                  fade(act ? ui(kWhite) : ui(Rgba{0xcc, 0xcc, 0xcc, 255})));
        if (h && in.pressed && !in.consumed) {
          in.consumed = true;
          if (idx != i) idx = i, changed = true;
        }
        cx += ow;
      }
      y += rh;
      return changed;
    };
    // A slider: shows `v` live while dragging; returns true when let go on a new value.
    auto slider = [&](int id, std::string_view label, float& v, float lo, float hi, float step,
                      const std::function<std::string(float)>& fmt) {
      const float rh = S(34), lh = text.line_height(Font::Normal);
      text.draw(Font::Normal, label, x0, y + (rh - lh) / 2, fade(ui(kWhite)));
      static float drag_v = 0;
      const bool dragging = slider_drag == id;
      float shown = dragging ? drag_v : v;
      const std::string val = fmt(shown);
      const float vw = text.measure(Font::Small, "000%").w + S(8);
      const float tw = std::min(S(180), x1 - x0 - S(160));
      const float tx = x1 - vw - tw, ty = y + rh / 2;
      FRect hitr{tx - S(6), y + S(4), tw + S(12), rh - S(8)};
      const bool h = row_input_ok && hitr.contains(in.mx, in.my);
      if (h && in.pressed && !in.consumed) {
        in.consumed = true;
        slider_drag = id;
      }
      bool committed = false;
      if (slider_drag == id) {
        const float k = std::clamp((in.mx - tx) / tw, 0.f, 1.f);
        drag_v = std::clamp(std::round((lo + k * (hi - lo)) / step) * step, lo, hi);
        shown = drag_v;
        if (!in.held) {  // let go: apply
          slider_drag = -1;
          if (std::fabs(drag_v - v) > 1e-4f) v = drag_v, committed = true;
        }
      }
      const float k = (shown - lo) / (hi - lo);
      batch.rrect({tx, ty - S(2), tw, S(4)}, S(2), fade(ui(Rgba{0x44, 0x44, 0x44, 255})));
      batch.rrect({tx, ty - S(2), tw * k, S(4)}, S(2), fade(acc()));
      const float kr = (h || slider_drag == id) ? S(8) : S(7);
      batch.rrect({tx + tw * k - kr, ty - kr, 2 * kr, 2 * kr}, kr, fade(ui(kWhite)));
      batch.flush(ren);
      text.draw(Font::Small, fmt(shown), x1 - vw + S(8), y + (rh - text.line_height(Font::Small)) / 2,
                fade(ui(Rgba{0xcc, 0xcc, 0xcc, 255})));
      y += rh;
      return committed;
    };
    auto info = [&](std::string_view t) {
      const auto ts = text.measure(Font::Small, t, int(x1 - x0));
      text.draw(Font::Small, t, x0, y, fade(dimtxt), int(x1 - x0));
      y += ts.h + S(8);
    };
    auto action = [&](std::string_view label, std::string_view btn_label) {
      const float rh = S(34), lh = text.line_height(Font::Normal);
      text.draw(Font::Normal, label, x0, y + (rh - lh) / 2, fade(ui(kWhite)));
      const float bw = text.measure(Font::Normal, btn_label).w + S(20);
      FRect b{x1 - bw, y + S(4), bw, rh - S(8)};
      const bool h = row_input_ok && b.contains(in.mx, in.my);
      batch.rrect(b, S(4), fade(mix(ui(Rgba{0x3a, 0x3a, 0x3a, 255}), ui(Rgba{0x50, 0x50, 0x50, 255}), hover_k(b, h, 9))));
      batch.flush(ren);
      text.draw(Font::Normal, btn_label, b.x + S(10), b.y + (b.h - lh) / 2, fade(ui(kWhite)));
      y += rh;
      if (h && in.pressed && !in.consumed) {
        in.consumed = true;
        return true;
      }
      return false;
    };

    switch (settings_tab) {
      case 0: {  // Chat
        section("CHAT");
        toggle("Show timestamps in chat", prefs.chat_timestamps);
        toggle("Show user IDs in chat", prefs.chat_ids);
        toggle("Color messages like names", prefs.chat_text_color, "Message text uses the sender's name color");
        toggle("Unspoiler", prefs.unspoiler, "Show spoilers as red text; hover for the normal look");
        toggle("No chat colors", prefs.chat_no_colors, "Names and messages in plain white");
        toggle("Hide chat", prefs.chat_hide, "Only the message box stays; Enter still opens chat");
        toggle("Cancel DMs when recipient leaves", prefs.cancel_dms);
        section("CONVENIENCE");
        toggle("Flash window on mentions & replies", prefs.flash_mention);
        bool side = chat_sidebar;
        if (toggle("Chat in a sidebar", side, "Docks chat on the left (also: the \u25E7 Chat button)"))
          set_chat_sidebar(side);
        break;
      }
      case 1: {  // Piano
        section("PIANO");
        toggle("Show piano notes", prefs.piano_notes);
        toggle("Hide piano", prefs.piano_hide);
        bool as = client.auto_sustain();
        if (toggle("Auto sustain", as, "Notes ring until released, without holding a pedal")) client.set_auto_sustain(as);
        {
          const float rh = S(34), lh = text.line_height(Font::Normal);
          text.draw(Font::Normal, "Transpose", x0, y + (rh - lh) / 2, fade(ui(kWhite)));
          char b[16];
          std::snprintf(b, sizeof b, "%+d", transpose);
          const float bw = S(28);
          FRect minus{x1 - bw * 2 - S(56), y + S(4), bw, rh - S(8)}, plus{x1 - bw, y + S(4), bw, rh - S(8)};
          for (auto [r, l, d] : {std::tuple{minus, "−", -1}, std::tuple{plus, "+", 1}}) {
            const bool h = row_input_ok && r.contains(in.mx, in.my);
            batch.rrect(r, S(4), fade(mix(ui(Rgba{0x3a, 0x3a, 0x3a, 255}), ui(Rgba{0x50, 0x50, 0x50, 255}), hover_k(r, h, 10))));
            batch.flush(ren);
            const auto ls = text.measure(Font::Bold, l);
            text.draw(Font::Bold, l, r.x + (r.w - ls.w) / 2, r.y + (r.h - ls.h) / 2, fade(ui(kWhite)));
            if (h && in.pressed && !in.consumed) {
              in.consumed = true;
              transpose = std::clamp(transpose + d, -24, 24);
            }
          }
          const auto ts = text.measure(Font::Bold, b);
          text.draw(Font::Bold, b, minus.x + bw + (S(56) + bw - bw - ts.w) / 2 + S(0), y + (rh - lh) / 2, fade(ui(kWhite)));
          y += rh;
        }
        break;
      }
      case 2: {  // MIDI
        section("MIDI INPUT");
        if (toggle("Disable MIDI drum channel (channel 10)", prefs.midi_no_drums)) apply_prefs();
        section("MIDI OUTPUT");
        toggle("Output own notes to MIDI", prefs.midi_out_own, "Your notes go to MIDI outputs too, not just others'");
        section("DEVICES");
        if (!midi.available()) {
          info("MIDI support isn't available in this build.");
        } else {
          const std::string st = midi.status();
          info(!st.empty() ? st
                           : std::to_string(midi.inputs().size()) + " input(s), " + std::to_string(midi.outputs().size()) +
                                 " output(s). Devices are picked up when plugged in.");
          if (action("MIDI connections", "MIDI In/Out…")) {
            close_settings(true);
            toggle_midi_dialog();
          }
        }
        break;
      }
      case 3: {  // Audio
        section("OUTPUT");
        {
          const float rh = S(34), lh = text.line_height(Font::Normal);
          text.draw(Font::Normal, "Volume", x0, y + (rh - lh) / 2, fade(ui(kWhite)));
          const float tw = std::min(S(180), x1 - x0 - S(200));
          if (audio.is_open()) volume_control(x1 - volume_control_w(tw), y + rh / 2, tw, ModalL, 3);
          else text.draw(Font::Small, "audio is off", x1 - S(80), y + (rh - lh) / 2, fade(dimtxt));
          y += rh;
        }
        if (audio.is_open()) {
          if (action("Instrument: " + audio.sound_name(), "Choose…")) {
            close_settings(true);
            sound_list_open = true;
            if (auto a = anchors.find("sound-btn"); a != anchors.end()) sound_anchor_x = a->second.x;
            sf_files = AudioOut::find_soundfonts();
            return;
          }
          char b[160];
          std::snprintf(b, sizeof b, "%d Hz · %d-frame buffer (%.1f ms) · up to %d voices", 48000, opt.audio_frames,
                        opt.audio_frames / 48.0, opt.max_voices);
          info(b);
        }
        break;
      }
      case 4: {  // Performance
        section("RENDERING");
        if (toggle("VSync", prefs.vsync, "Off lowers latency; the frame rate limit below still applies")) apply_prefs();
        {
          static const int caps[] = {0, 30, 60, 120, 144, 240};
          int idx = 0;
          for (int i = 0; i < 6; i++)
            if (caps[i] == prefs.fps_cap) idx = i;
          if (choice("Frame rate limit", {"Off", "30", "60", "120", "144", "240"}, idx)) prefs.fps_cap = caps[idx];
        }
        if (toggle("Smooth cursors", prefs.smooth_cursors, "Glide other players' cursors between updates"))
          apply_prefs();
        toggle("Reduce motion", prefs.reduce_motion, "No slide/fade animations or name hops");
        toggle("Show performance overlay (F3)", show_stats);
        char b[160];
        std::snprintf(b, sizeof b, "Now: %.0f fps · %zu players · %zu notes on screen", fps,
                      client.participants().size(), vis.size());
        info(b);
        break;
      }
      case 5: {  // Misc
        section("ROOMS");
        toggle("Rejoin the last room on launch", prefs.rejoin_room, "Off: vibempp starts in the lobby");
        section("VIEW");
        toggle("Force dark background", prefs.dark_bg);
        toggle("Hide all cursors", prefs.hide_cursors);
        if (toggle("Show your own cursor", prefs.own_cursor)) apply_prefs();
        toggle("Only move cursor with Shift pressed", prefs.cursor_shift_only,
               "Others see your cursor move only while you hold Shift");
        toggle("Hide all bots", prefs.hide_bots, "Users tagged BOT: their name and cursor");
        toggle("Snowflakes", prefs.snowflakes);
        section("DRAWINGS");
        if (toggle("Show and make drawings", prefs.drawings,
                   "From the MPP drawing userscript: Shift+drag to draw, Ctrl+drag to erase") &&
            !prefs.drawings)
          drawings_off();
        section("SITE IMAGES");
        info(img_crown ? "Crown, cursor and icons are loaded from " + site_dir
                       : "Not found: " + site_dir + " (use --site-assets DIR)");
        break;
      }
      case 6: {  // Appearance
        section(kWeb ? "SIZE" : "WINDOW");
        if (!kWeb && toggle("Fullscreen", prefs.fullscreen, "F11 or Alt+Enter")) apply_prefs();
        if (slider(1, "UI scale", prefs.ui_scale, kUiScaleMin, kUiScaleMax, 0.05f,
                   [](float v) { return std::to_string(int(std::lround(v * 100))) + "%"; })) {
          apply_scale();
          save_prefs();
          if (opt.persist) cfg.save();
        }
        info("Ctrl+= and Ctrl+- also change it; Ctrl+0 resets to 100%.");
        section("ICONS");
        toggle("Show button icons", prefs.button_icons,
               icons.empty() ? "mpp-icons not found (~/Documents/mpp-icons or config icons_dir)"
                             : "Pixel icons from mpp-icons in the bottom bar");
        section("THEME");
        {
          int idx = prefs.light_theme ? 1 : 0;
          if (choice("Mode", {"Dark", "Light"}, idx)) prefs.light_theme = idx == 1;
        }
        section("TEXT");
        if (choice("Text shadow", {"Site", "Soft", "Dark", "Off"}, prefs.text_shadow)) apply_text_shadow();
        info("Site: like multiplayerpiano.net (grey, 1 px). Soft: fainter. Dark: black. Off: none.");
        section("UI COLOR");
        info("Used for highlights, selections, switches and the active tab.");
        {
          static const Rgba kPresets[] = {{0x4a, 0x90, 0xd9, 255}, {0xff, 0x55, 0x00, 255}, {0x3d, 0x9a, 0x5c, 255},
                                          {0x9b, 0x59, 0xb6, 255}, {0xe8, 0x43, 0x93, 255}, {0xe0, 0xb0, 0x00, 255},
                                          {0x16, 0xa3, 0xa3, 255}, {0xe0, 0x48, 0x48, 255}};
          const float sw = S(30), gap = S(8);
          float sx = x0;
          for (const Rgba& c : kPresets) {
            FRect r{sx, y, sw, sw};
            const bool cur = c.r == ui_accent.r && c.g == ui_accent.g && c.b == ui_accent.b;
            const bool h = row_input_ok && r.contains(in.mx, in.my);
            if (cur || h) {
              batch.rrect({r.x - S(3), r.y - S(3), r.w + S(6), r.h + S(6)}, S(8), fade(ui(Rgba{0xff, 0xff, 0xff, uint8_t(cur ? 200 : 90)})));
            }
            batch.rrect(r, S(6), fade(c));
            batch.flush(ren);
            if (h && in.pressed && !in.consumed) {
              in.consumed = true;
              ui_accent = c;
              f_ui_color = to_hex(c);
            }
            sx += sw + gap;
          }
          y += sw + S(12);
        }
        {
          const float lh = text.line_height(Font::Normal), fh = S(26);
          text.draw(Font::Normal, "Custom (hex)", x0, y + (fh - lh) / 2, fade(ui(kWhite)));
          if (f_ui_color.empty() && focus != &f_ui_color) f_ui_color = to_hex(ui_accent);
          const float fw = S(110);
          field({x1 - fw - S(34), y, fw, fh}, f_ui_color, ModalL, false, "#4a90d9");
          Rgba c;
          if (parse_hex_color(f_ui_color, c)) ui_accent = c;
          batch.rrect({x1 - S(28), y, S(28), fh}, S(4), fade(ui_accent));
          batch.flush(ren);
          y += fh + S(12);
        }
        section("PREVIEW");
        {
          bool demo = true;
          FRect b1{x0, y, S(90), S(28)};
          button(b1, "Active", ModalL, true, true);
          button({x0 + S(100), y, S(90), S(28)}, "Button", ModalL, true, false);
          checkbox(x0 + S(206), y + S(7), "Checked", demo, ModalL);
          y += S(40);
        }
        break;
      }
      case 7: {  // Hats (github.com/Hri7566/hats): shown to people using the hats script or vibempp
        section("YOUR HAT");
        if (!hats_on()) {
          text.draw(Font::Small,
                    "No hats found. Put the hats repository at ~/source/repos/hats (or set hats_dir in the config) and "
                    "restart.",
                    x0, y, fade(dimtxt), int(x1 - x0));
          y += S(40);
          break;
        }
        text.draw(Font::Small, "Others with the MPP hats script (or vibempp) see it on your name, cursor and chat.", x0, y,
                  fade(dimtxt), int(x1 - x0));
        y += text.measure(Font::Small, "x", int(x1 - x0)).h + S(10);
        {  // preview: your name badge and cursor label wearing the hovered hat (else your own)
          const std::string& pid = hat_hovered.empty() ? my_hat : (hat_hovered == "-" ? std::string() : hat_hovered);
          const SiteImg* hat = pid.empty() ? nullptr : hat_image(pid);
          const Participant* me = client.online() ? client.find(client.own_id()) : nullptr;
          const std::string nm = me && !me->name.empty() ? me->name : "Anonymous";
          const Rgba col = me ? me->color : Rgba{0x55, 0x55, 0x55, 255};
          const FRect box{x0, y, x1 - x0, S(64)};
          batch.rrect(box, S(6), fade(ui(Rgba{0x00, 0x00, 0x00, 70})));
          // name badge, like the top bar: the hat 4 px in, 8 px up
          const auto ns = text.measure(Font::Normal, nm);
          const float bh = ns.h + S(6);
          const FRect badge{box.x + S(24), box.y + (box.h - bh) / 2 + S(4), ns.w + S(14), bh};
          batch.rrect(badge, S(3), fade(col));
          // cursor label, like on the piano: the hat right after the name
          const float cx = badge.x + badge.w + S(48), cy = box.y + S(8);
          const float lh = ns.h + S(2), hs = hat ? std::round(lh * 16.f / 18.f) : 0.f;
          const float lx = cx + S(10), ly = cy + S(24);
          const float lw = ns.w + S(10) + (hat ? hs - S(5) : 0.f);
          batch.rrect({lx, ly, lw, lh}, S(3), fade(col));
          batch.flush(ren);
          if (img_cursor) blit(img_cursor, cx - S(2) * 1.15f, cy - S(2) * 1.15f, 1.15f, ca);
          text.draw(Font::Normal, nm, badge.x + S(7), badge.y + (badge.h - ns.h) / 2, fade(kWhite));
          text.draw(Font::Normal, nm, lx + S(5), ly + S(1), fade(kWhite));
          if (hat) {
            blit(*hat, badge.x + S(4), badge.y - S(8), 1, ca);
            blit(*hat, lx + S(5) + ns.w, ly - std::round(hs * 6.f / 16.f), hs / S(16), ca);
          }
          std::string cap = "Your hat";
          const std::string& shown = hat_hovered.empty() ? my_hat : (hat_hovered == "-" ? std::string() : hat_hovered);
          std::string shown_name = "None";
          for (const auto& [hid, hn] : hat_list)
            if (hid == shown) shown_name = hn;
          cap = (hat_hovered.empty() ? "Your hat: " : "Preview: ") + shown_name;
          const auto cs = text.measure(Font::Small, cap);
          text.draw(Font::Small, cap, box.x + box.w - cs.w - S(10), box.y + S(6), fade(dimtxt));
          y += box.h + S(12);
        }
        std::string hovered_now;
        const float name_lh = text.line_height(Font::Small);
        const float tw = S(88), th = S(6) + S(32) + S(4) + 2 * name_lh + S(5), g = S(4);
        const int cols = std::max(1, int((x1 - x0 + g) / (tw + g)));
        const float gx = x0 + ((x1 - x0) - (float(cols) * (tw + g) - g)) / 2;
        for (int i = 0; i <= int(hat_list.size()); i++) {
          const std::string id = i == 0 ? std::string() : hat_list[size_t(i - 1)].first;
          const std::string name = i == 0 ? std::string("None") : hat_list[size_t(i - 1)].second;
          const FRect t{gx + float(i % cols) * (tw + g), y + float(i / cols) * (th + g), tw, th};
          if (t.y + t.h < content.y || t.y > content.y + content.h) continue;  // off screen
          const bool sel = id == my_hat, h = row_input_ok && t.contains(in.mx, in.my);
          const float hk = hover_k(src_hash(id) * 7ull + 77, h);
          if (h) hovered_now = id.empty() ? "-" : id;
          if (sel) batch.rrect(t, S(5), fade(acc_dim(0.25f)));
          if (hk > 0) batch.rrect(t, S(5), fade(ui(Rgba{0xff, 0xff, 0xff, uint8_t(22 * hk)})));
          if (sel) batch.rring(t, S(5), std::max(1.f, S(2)), fade(acc()));
          batch.flush(ren);
          const float isz = S(32);
          if (const SiteImg* im = i ? hat_image(id) : nullptr) {
            blit(*im, std::round(t.x + (t.w - isz) / 2), t.y + S(6), 2, ca);
          } else {
            const auto xs = text.measure(Font::Large, "✕");
            text.draw(Font::Large, "✕", t.x + (t.w - xs.w) / 2, t.y + S(6) + (isz - xs.h) / 2, fade(dimtxt));
          }
          // the name on up to two centered lines, cut with an ellipsis only if it still doesn't fit
          const float maxw = tw - S(6);
          auto cut = [&](std::string s) {
            if (text.measure(Font::Small, s).w <= maxw) return s;
            while (!s.empty() && text.measure(Font::Small, s + "…").w > maxw) {
              s.pop_back();
              while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
            }
            while (!s.empty() && s.back() == ' ') s.pop_back();
            return s + "…";
          };
          std::string l1 = name, l2;
          if (text.measure(Font::Small, name).w > maxw) {  // break at the last space that fits
            size_t brk = std::string::npos;
            for (size_t p = name.find(' '); p != std::string::npos; p = name.find(' ', p + 1))
              if (text.measure(Font::Small, std::string_view(name).substr(0, p)).w <= maxw) brk = p;
              else break;
            if (brk != std::string::npos) {
              l1 = name.substr(0, brk);
              l2 = cut(name.substr(brk + 1));
            } else {
              l1 = cut(name);
            }
          }
          float ly = t.y + S(6) + isz + S(4);
          for (const std::string* ln : {&l1, &l2}) {
            if (ln->empty()) continue;
            const auto ns = text.measure(Font::Small, *ln);
            text.draw(Font::Small, *ln, t.x + (t.w - ns.w) / 2, ly, fade(ui(kWhite)));
            ly += name_lh;
          }
          if (h && in.pressed && !in.consumed) {
            in.consumed = true;
            if (id != my_hat) set_my_hat(id);
          }
        }
        hat_hovered = hovered_now;
        const int rows = (int(hat_list.size()) + 1 + cols - 1) / cols;
        y += float(rows) * (th + g) + S(8);
        break;
      }
      default: {  // Account
        if (action("Antibot warning", "Read again…")) {
          close_settings(true);
          show_antibot_page();
          return;
        }
        if (!kWeb && action("Log in with Discord", discord_waiting ? "Waiting…" : "Open browser…") && !discord_waiting)
          start_discord_login();
        if (!discord_status.empty()) {
          text.draw(Font::Small, discord_status, x0, y, fade(discord_waiting ? acc_text() : Rgba{0xff, 0x8a, 0x80, 255}));
          y += S(20);
        }
        section("SERVER");
        const float fw = x1 - x0, fh = S(26);
        text.draw(Font::Normal, "Server URL (reconnects on OK)", x0, y, fade(ui(kWhite)));
        y += S(20);
        field({x0, y, fw, fh}, f_url, ModalL);
        y += fh + S(10);
        text.draw(Font::Normal, "Token (stored in your config file)", x0, y, fade(ui(kWhite)));
        y += S(20);
        field({x0, y, fw, fh}, f_token, ModalL, true, "(none — server assigns one)");
        y += fh + S(12);
        section("YOU");
        if (action("Name and color", "Change…")) {
          close_settings(true);
          open_modal(Modal::UserSettings);
          return;
        }
        break;
      }
    }
    // scroll range
    const float content_h = y + settings_sc.pos - content.y + S(10);
    settings_sc.target = std::clamp(settings_sc.target, 0.f, std::max(0.f, content_h - content.h));
    settings_sc.step(anim_dt);
    SDL_SetRenderClipRect(ren, nullptr);
    if (content_h > content.h + 1) {  // scrollbar
      const float bh = content.h * content.h / content_h;
      const float by = content.y + (content.h - bh) * (settings_sc.pos / std::max(1.f, content_h - content.h));
      batch.rrect({content.x + content.w - S(5), by, S(3), bh}, S(1.5f), ui(Rgba{0xff, 0xff, 0xff, 60}));
      batch.flush(ren);
    }
    // OK, like the site's button at the bottom right
    const float bw = S(96), bh = S(32);
    FRect ok{box.x + box.w - bw - S(12), box.y + box.h - bh - S(11), bw, bh};
    {
      const bool h = hit(ok, ModalL);
      batch.rrect(ok, S(5), mix(ui(Rgba{0x11, 0x11, 0x11, 255}), ui(Rgba{0x22, 0x22, 0x22, 255}), hover_k(ok, h, 11)));
      batch.rring(ok, S(5), std::max(1.f, S(1)), ui(Rgba{0x44, 0x44, 0x44, 255}));
      batch.flush(ren);
      const auto ts = text.measure(Font::Large, "Ok");
      text.draw(Font::Large, "Ok", ok.x + (ok.w - ts.w) / 2, ok.y + (ok.h - ts.h) / 2, ui(kWhite));
      if (clicked(ok, ModalL)) {
        submit_modal();
        return;
      }
    }
    text.draw(Font::Small, "Changes apply right away.", box.x + S(16), ok.y + (bh - text.line_height(Font::Small)) / 2,
              ui(Rgba{0x77, 0x77, 0x77, 255}));
    if (in.pressed && !in.consumed) {
      if (!box.contains(in.mx, in.my)) close_settings(false);
      in.consumed = true;
    }
  }

  // Closes the settings dialog, saving toggles. `keep_account` skips URL/token edits.
  void close_settings(bool keep_account) {
    (void)keep_account;
    save_prefs();
    if (opt.persist) cfg.save();
    modal = Modal::None;
    set_focus(nullptr);
  }

  // Draws the modal into an offscreen texture, then composites it at
  // modal_alpha; after closing, the last frame fades out.
  void draw_modal_faded() {
    if (modal != Modal::None) {
      if (!modal_tex || modal_tex_w != W || modal_tex_h != H) {
        if (modal_tex) SDL_DestroyTexture(modal_tex);
        modal_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, W, H);
        modal_tex_w = W;
        modal_tex_h = H;
        if (modal_tex) SDL_SetTextureBlendMode(modal_tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
      }
      if (!modal_tex) return draw_modal();  // no render targets: draw directly
      SDL_Texture* prev = SDL_GetRenderTarget(ren);
      SDL_SetRenderTarget(ren, modal_tex);
      SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
      SDL_RenderClear(ren);
      draw_modal();
      batch.flush(ren);
      SDL_SetRenderTarget(ren, prev);
      modal_tex_ok = true;
    }
    if (!modal_tex_ok || !modal_tex || modal_alpha <= 0) return;
    // the target holds premultiplied color: scale color and alpha together
    SDL_SetTextureColorModFloat(modal_tex, modal_alpha, modal_alpha, modal_alpha);
    SDL_SetTextureAlphaModFloat(modal_tex, modal_alpha);
    SDL_FRect d{0, 0, float(W), float(H)};
    SDL_RenderTexture(ren, modal_tex, nullptr, &d);
  }

  void draw_modal() {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    if (modal == Modal::Login) return draw_login();
    if (modal == Modal::Antibot) return draw_antibot_page();
    if (modal == Modal::Settings) return draw_settings();
    if (modal == Modal::None) return;
    const float ap = appear(modal_open_t, 180);
    batch.rect(0, 0, float(W), float(H), {0, 0, 0, uint8_t(120 * ap)});
    const float mw = std::min(S(380), float(W) - S(20));
    const float mw0 = std::min(S(380), float(W) - S(20));
    const int pwrap = int(mw0 - S(32));
    const float prompt_h = text.measure(Font::Normal, prompt_text, pwrap).h;
    float mh = modal == Modal::NewRoom        ? S(150)
               : modal == Modal::RoomSettings ? S(300)
               : modal == Modal::UserSettings ? S(210)
               : modal == Modal::Settings     ? S(210)
               : modal == Modal::SiteBan      ? S(370) + (ban_error.empty() ? 0 : S(18))
                                              : S(104) + prompt_h + (prompt_field ? S(34) : 0);
    FRect box{(float(W) - mw) / 2, (float(H) - mh) / 2 + (1 - ap) * S(20), mw, mh};
    batch.rrect({box.x + S(3), box.y + S(5), box.w, box.h}, S(10), {0, 0, 0, uint8_t(80 * ap)});  // shadow
    batch.rrect(box, S(10), ui(Rgba{0x1c, 0x1c, 0x1e, 222}));  // translucent: the room shows through
    batch.rring(box, S(10), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, 40}));
    batch.flush(ren);
    const Rgba dark = ui(Rgba{0xee, 0xee, 0xee, 255});
    float x = box.x + S(16), y = box.y + S(14);
    const float fw = mw - S(32), fh = S(24);
    auto label = [&](std::string_view t) {
      text.draw(Font::Normal, t, x, y, dark);
      y += S(18);
    };
    if (modal == Modal::NewRoom) {
      text.draw(Font::Large, "New Room", x, y, dark);
      y += S(30);
      field({x, y, fw, fh}, f_room_name, ModalL, false, "Room name");
      y += fh + S(10);
      checkbox(x, y, "Visible in room list", f_visible, ModalL);
    } else if (modal == Modal::RoomSettings) {
      text.draw(Font::Large, "Room Settings", x, y, dark);
      y += S(30);
      checkbox(x, y, "Visible", f_visible, ModalL);
      checkbox(x + fw / 2, y, "Chat enabled", f_chat, ModalL);
      y += S(22);
      checkbox(x, y, "Only owner can play", f_crownsolo, ModalL);
      checkbox(x + fw / 2, y, "No cussing", f_nocuss, ModalL);
      y += S(28);
      label("Inner color / outer color (hex)");
      field({x, y, fw / 2 - S(4), fh}, f_color, ModalL, false, "#3b5054");
      field({x + fw / 2 + S(4), y, fw / 2 - S(4), fh}, f_color2, ModalL, false, "(none)");
      y += fh + S(10);
      label("User limit (0-99)");
      field({x, y, S(80), fh}, f_limit, ModalL);
    } else if (modal == Modal::Prompt) {
      text.draw(Font::Large, prompt_title, x, y, dark);
      y += S(30);
      text.draw(Font::Normal, prompt_text, x, y, dark, pwrap);
      y += prompt_h + S(8);
      if (prompt_field) field({x, y, fw, fh}, f_prompt, ModalL);
    } else if (modal == Modal::SiteBan) {
      draw_siteban_body(x, y, fw, fh, dark);
    } else if (modal == Modal::Settings) {
      text.draw(Font::Large, "Settings", x, y, dark);
      y += S(30);
      label("Server URL (reconnects on change)");
      field({x, y, fw, fh}, f_url, ModalL);
      y += fh + S(8);
      label("Token (stored in your config file)");
      field({x, y, fw, fh}, f_token, ModalL, true, "(none — server assigns one)");
      y += fh + S(8);
      text.draw(Font::Small, "Your name and color: click your own name at the top left.", x, y,
                ui(Rgba{0x99, 0x99, 0x99, 255}), int(fw));
    } else {
      text.draw(Font::Large, "Your name & color", x, y, dark);
      y += S(30);
      label("Name");
      field({x, y, fw, fh}, f_name, ModalL, false, "My fancy new name");
      y += fh + S(8);
      label("Color (hex)");
      field({x, y, fw - S(34), fh}, f_color, ModalL, false, "#ff8ff9");
      Rgba preview;
      batch.rrect({x + fw - S(28), y, S(28), fh}, S(3),
                  parse_hex_color(f_color, preview) ? preview : ui(Rgba{0x77, 0x77, 0x77, 255}));
      batch.flush(ren);
      y += fh + S(10);
      if (const Participant* me = client.own()) {  // your id, click to copy
        const std::string& uid = me->user_id.empty() ? me->id : me->user_id;
        const std::string idl = "ID: " + uid;
        const auto is = text.measure(Font::Small, idl);
        FRect ir{x, y, is.w, is.h};
        const bool ih = hit(ir, ModalL);
        text.draw(Font::Small, idl, x, y, ih ? dark : ui(Rgba{0x99, 0x99, 0x99, 255}));
        if (ih) want_hand = true;
        if (now_ms - id_copied_t < 1500 && id_copied == uid)
          text.draw(Font::Small, "  copied ✓", x + is.w, y, {0x8f, 0xd0, 0x8f, 255});
        if (clicked(ir, ModalL)) {
          set_clipboard(uid);
          id_copied = uid;
          id_copied_t = now_ms;
        }
      }
    }
    const float bw = S(90), bh = S(26);
    const float by = box.y + box.h - bh - S(12);
    const char* ok_label = modal == Modal::NewRoom ? "Create"
                           : modal == Modal::SiteBan ? "Ban"
                           : modal == Modal::Prompt ? "OK"
                                                    : "Apply";
    if (button({box.x + box.w - bw - S(12), by, bw, bh}, ok_label, ModalL)) submit_modal();
    if (button({box.x + box.w - 2 * bw - S(20), by, bw, bh}, "Cancel", ModalL)) {
      modal = Modal::None;
      set_focus(nullptr);
    }
    if (modal == Modal::RoomSettings && button({box.x + S(12), by, bw + S(10), bh}, "Drop crown", ModalL)) {
      client.give_crown("");
      modal = Modal::None;
    }
    if (modal == Modal::SiteBan) draw_ban_reason_list();
    if (in.pressed && !in.consumed) {
      if (!box.contains(in.mx, in.my)) {
        modal = Modal::None;
        set_focus(nullptr);
      }
      in.consumed = true;
    }
  }

  // ---- the MIDI Connections dialog body ----
  static constexpr float kMidiRow = 46, kMidiHead = 30, kMidiFoot = 26;
  float midi_body_h() const {
    const auto n = [](size_t c) { return float(std::max<size_t>(1, c)); };
    return S(4) + 2 * S(kMidiHead) + S(kMidiRow) * (n(midi.inputs().size()) + n(midi.outputs().size())) + S(kMidiFoot);
  }
  // ALSA names look like "Client name:Port name 130:0": a title, and the rest below it
  static std::pair<std::string, std::string> split_port_name(const std::string& n) {
    std::string addr, rest = n;
    if (auto sp = rest.rfind(' '); sp != std::string::npos && rest.find(':', sp) != std::string::npos &&
                                   std::isdigit(uint8_t(rest.back()))) {
      addr = rest.substr(sp + 1);
      rest.resize(sp);
    }
    std::string title = rest, sub;
    if (auto c = rest.find(':'); c != std::string::npos && c > 0) {
      title = rest.substr(0, c);
      sub = rest.substr(c + 1);
    }
    if (!addr.empty()) sub += (sub.empty() ? "" : "  ·  ") + addr;
    return {title, sub};
  }
  std::unordered_map<std::string, float> midi_switch_k;  // animated switch positions, by port
  // Device cards with a switch each; click anywhere on a card to turn it on/off.
  // Returns true (the dialog's own clicks never dismiss it).
  bool draw_midi_body(const FRect& r, float y, float a) {
    const float rowh = S(kMidiRow), headh = S(kMidiHead);
    const float lx = r.x + S(10), rw = r.w - S(20);
    y += S(4);
    auto section = [&](const char* title, const std::vector<MidiPort>& ports, bool outputs) {
      // heading like the settings sections: small accent caps and a count
      const float th = text.line_height(Font::Small);
      const float tw = text.draw(Font::Small, title, lx + S(2), y + (headh - th) / 2 + S(3), with_alpha(acc_text(), a)).w;
      size_t on = 0;
      for (auto& p : ports) on += p.enabled;
      const std::string cnt = ports.empty() ? "" : std::to_string(on) + " of " + std::to_string(ports.size()) + " on";
      text.draw(Font::Small, cnt, lx + S(2) + tw + S(8), y + (headh - th) / 2 + S(3),
                with_alpha(ui(Rgba{0x88, 0x88, 0x88, 255}), a));
      y += headh;
      if (ports.empty()) {
        // an empty slot where a device card would be: a faint outline, quiet text
        // where a device's name would start (fade_in keeps the colors' own alpha)
        FRect er{lx, y + S(3), rw, rowh - S(6)};
        batch.rrect(er, S(6), fade_in(ui(Rgba{0xff, 0xff, 0xff, 6}), a));
        batch.rring(er, S(6), std::max(1.f, S(1)), fade_in(ui(Rgba{0xff, 0xff, 0xff, 26}), a));
        batch.flush(ren);
        const char* msg = outputs ? "No outputs connected" : "No inputs connected";
        const auto ms = text.measure(Font::Normal, msg);
        text.draw(Font::Normal, msg, er.x + S(12), er.y + (er.h - ms.h) / 2, fade_in(ui(Rgba{0x8a, 0x8a, 0x8e, 255}), a));
        y += rowh;
        return;
      }
      for (size_t i = 0; i < ports.size(); i++) {
        const auto& p = ports[i];
        FRect card{lx, y + S(3), rw, rowh - S(6)};
        const bool h = hit(card, Base);
        const float hk = hover_k(src_hash(p.name) * 31ull + (outputs ? 18 : 17), h);
        batch.rrect(card, S(6), with_alpha(mix(ui(Rgba{0x2a, 0x2a, 0x2c, 255}), ui(Rgba{0x38, 0x38, 0x3b, 255}), hk), a));
        batch.flush(ren);
        // switch, animated toward the port's state
        const std::string key = (outputs ? "o:" : "i:") + p.name;
        auto [it, fresh] = midi_switch_k.try_emplace(key, p.enabled ? 1.f : 0.f);
        float& k = it->second;
        const float tgt = p.enabled ? 1.f : 0.f;
        k = prefs.reduce_motion ? tgt : k + (tgt - k) * (1 - std::exp(-anim_dt * 18));
        const float sw = S(36), sh = S(20);
        FRect sr{card.x + card.w - sw - S(12), card.y + (card.h - sh) / 2, sw, sh};
        batch.rrect(sr, sh / 2, with_alpha(mix(ui(Rgba{0x55, 0x55, 0x58, 255}), ui_accent, k), a));
        const float kr = sh / 2 - S(2.5f);
        batch.rrect({sr.x + S(2.5f) + k * (sw - sh), sr.y + S(2.5f), 2 * kr, 2 * kr}, kr, with_alpha(kWhite, a));
        batch.flush(ren);
        // name: title, and port / address below it
        auto [title, sub] = split_port_name(p.name);
        const float nh = text.line_height(Font::Normal), shh = sub.empty() ? 0 : text.line_height(Font::Small);
        const float ty = card.y + (card.h - nh - shh) / 2;
        const SDL_Rect clip{int(card.x), int(card.y), int(sr.x - S(10) - card.x), int(card.h)};
        SDL_SetRenderClipRect(ren, &clip);
        text.draw(Font::Normal, title, card.x + S(12), ty,
                  with_alpha(p.enabled ? ui(kWhite) : ui(Rgba{0xbb, 0xbb, 0xbb, 255}), a));
        if (!sub.empty())
          text.draw(Font::Small, sub, card.x + S(12), ty + nh, with_alpha(ui(Rgba{0x88, 0x88, 0x88, 255}), a));
        SDL_SetRenderClipRect(ren, nullptr);
        if (h) want_hand = true;
        if (clicked(card, Base)) {
          if (outputs) midi.set_output_enabled(i, !p.enabled);
          else midi.set_input_enabled(i, !p.enabled);
          save_midi();
          return;  // the list may have changed
        }
        y += rowh;
      }
    };
    section("INPUTS", midi.inputs(), false);
    section("OUTPUTS", midi.outputs(), true);
    const std::string st = midi.status();
    const std::string foot = st.empty() ? "Devices show up here when plugged in." : st;
    text.draw(Font::Small, foot, lx + S(2), y + (S(kMidiFoot) - text.line_height(Font::Small)) / 2 + S(2),
              with_alpha(ui(Rgba{0x77, 0x77, 0x77, 255}), a));
    return true;
  }

  void draw_notifications(double now) {
    std::optional<Text::NoShadow> light_ns;
    if (prefs.light_theme) light_ns.emplace(text);  // no #444 smear under dark text
    float y = S(50);
    // notices aimed at the same element stack upward instead of overlapping
    std::unordered_map<std::string, float> stack_top;
    for (size_t i = 0; i < notices.size();) {
      Notice& n = notices[i];
      if (now > n.expires) {
        notices.erase(notices.begin() + long(i));
        continue;
      }
      // fade in over 250 ms (easing out, rising a little into place); fade out at the end
      const float a_in = prefs.reduce_motion ? 1.f : float(std::clamp((now - n.created) / 250.0, 0.0, 1.0));
      const float ein = 1 - (1 - a_in) * (1 - a_in);
      const float a = std::min(ein, float(std::clamp((n.expires - now) / 400.0, 0.0, 1.0)));
      const float rise = (1 - ein) * S(8);
      const auto tgt = resolve_target(n.target);
      const float w = std::min(tgt ? S(400) : S(340), float(W) - S(20));  // the site's "classic" width
      const int wrap = int(w - S(20));
      // body with clickable links
      const auto spans = chatfmt::parse(n.text);
      std::vector<Text::RichSpan> rs;
      for (auto& sp : spans) rs.push_back({sp.text, (sp.style & chatfmt::kBold) ? Font::Bold : Font::Normal});
      Text::Size ts;
      const auto& pieces = text.rich(rs, wrap, &ts);
      // title row: the text, a gap, the orange rule, then a gap before the body
      const float title_txt_h = text.line_height(Font::Bold);
      const float title_h = n.short_ || n.title.empty() ? 0.f : title_txt_h + S(12);
      // the MIDI dialog: "Inputs" / "Outputs" headings, one row per device
      const float m_body = n.midi ? midi_body_h() : 0.f;
      const float h = S(12) + title_h + (n.midi ? m_body : ts.h);
      FRect r{(float(W) - w) / 2, y, w, h};
      bool arrow = false, stacked = false;
      if (tgt) {  // like the site: centered a quarter into the target, just above it
        r.x = tgt->x - w / 2 + tgt->w / 4;
        r.x = std::clamp(r.x, 0.f, std::max(0.f, float(W) - w));
        r.y = tgt->y - h - S(10);
        const std::string tkey = std::to_string(int(tgt->x)) + "," + std::to_string(int(tgt->y));
        if (auto st = stack_top.find(tkey); st != stack_top.end()) {
          r.y = std::min(r.y, st->second - h - S(8));
          stacked = true;  // only the lowest one points at the target
        }
        stack_top[tkey] = r.y;
        arrow = r.y >= S(2);
        if (!arrow) r.y = tgt->y + tgt->h + S(10);  // no room above: below it instead
      }
      r.y += rise;  // after stacking, so neighbours don't jump while one fades in
      const Rgba bg = ui(Rgba{0x1c, 0x1c, 0x1e, uint8_t(235 * a)});
      batch.rrect(r, S(5), bg);
      if (tgt && !stacked) {  // pointer toward the target
        const float ax = std::clamp(tgt->x + tgt->w / 2, r.x + S(10), r.x + r.w - S(10));
        if (arrow) batch.tri(ax - S(6), r.y + r.h, ax + S(6), r.y + r.h, ax, r.y + r.h + S(9), bg);
        else batch.tri(ax - S(6), r.y, ax, r.y - S(9), ax + S(6), r.y, bg);
      }
      batch.flush(ren);
      if (title_h > 0) {
        text.draw(Font::Bold, n.title, r.x + S(10), r.y + S(6), with_alpha(ui(Rgba{0xf4, 0xf4, 0xf4, 255}), a));
        batch.rect(r.x + S(10), r.y + S(6) + title_txt_h + S(4), r.w - S(20), std::max(1.f, S(1)),
                   with_alpha(acc(), a));  // the site's orange rule under the title
        batch.flush(ren);
      }
      bool link_clicked = false;
      if (n.midi) {
        link_clicked = draw_midi_body(r, r.y + S(6) + title_h, a);  // clicks in it don't close it
        if (n.expires > now + 60000) {  // sticky: a ✕ to close (and the MIDI In/Out button)
          // centred on the title text, above the rule
          const auto xs = text.measure(Font::Normal, "✕");
          FRect xb{r.x + r.w - S(30), r.y + S(6) + (title_txt_h - S(22)) / 2, S(22), S(22)};
          const bool xh = hit(xb, Base);
          if (xh) {
            batch.rrect(xb, S(4), fade_in(ui(Rgba{0xff, 0xff, 0xff, 25}), a));
            batch.flush(ren);
          }
          text.draw(Font::Normal, "✕", xb.x + (xb.w - xs.w) / 2, xb.y + (xb.h - xs.h) / 2,
                    with_alpha(xh ? ui(kWhite) : ui(Rgba{0x99, 0x99, 0x99, 255}), a));
          if (clicked(xb, Base)) n.expires = now + 200;
          link_clicked = true;
        }
      }
      for (const auto& pc : pieces) {
        if (n.midi) break;
        const bool link = pc.span >= 0 && (spans[size_t(pc.span)].style & chatfmt::kLink);
        const float bx = r.x + S(10), by = r.y + S(6) + title_h;
        FRect pr{bx + pc.x, by + pc.y, pc.w, pc.h};
        const bool lh = link && hit(pr, Base);
        const Rgba c = link ? (lh ? Rgba{0xff, 0x44, 0x88, 255} : Rgba{0xff, 0x55, 0x77, 255}) : ui(Rgba{0xdd, 0xdd, 0xdd, 255});
        text.draw_piece(pc, bx, by, with_alpha(c, a));
        if (lh) {
          want_hand = true;
          batch.rect(pr.x, pr.y + pr.h * 0.86f, pr.w, std::max(1.f, S(1)), with_alpha(c, a));
          batch.flush(ren);
          if (clicked(pr, Base)) {
            SDL_OpenURL(spans[size_t(pc.span)].ref.c_str());
            link_clicked = true;
          }
        }
      }
      if (!link_clicked && clicked(r, Base)) n.expires = std::min(n.expires, now + 200);
      if (!tgt) y += h + S(6);
      i++;
    }
  }

  void draw_stats() {
    if (!show_stats) return;
    const auto& cs = client.stats();
    const auto& ns = client.net_stats();
    std::vector<float> ring;
    for (float v : frame_ms_ring)
      if (v > 0) ring.push_back(v);
    if (ring.empty()) ring.push_back(0);
    char buf[1024];
    const double lat_avg = cs.queue_lat_n ? cs.queue_lat_sum_ms / double(cs.queue_lat_n) : 0;
    std::snprintf(buf, sizeof buf,
                  "fps %.0f | frame p50 %.2f p99 %.2f max %.2f ms\n"
                  "net in %.1f KiB (%llu frames) out %.1f KiB (%llu frames)\n"
                  "msgs/s %.0f | notes/s %.0f | parse %.1f us/payload | queue lat avg %.2f max %.2f ms\n"
                  "voices %u (peak %u) steals %llu | dsp %.1f%% | synth max block %.0f us\n"
                  "ppl %zu | text cache %zu (hit %.1f%%) | vis queue %zu | transpose %d | offset %.0f ms",
                  fps, percentile(ring, 0.5), percentile(ring, 0.99), *std::max_element(ring.begin(), ring.end()),
                  double(ns.bytes_in.load()) / 1024, (unsigned long long)ns.frames_in.load(),
                  double(ns.bytes_out.load()) / 1024, (unsigned long long)ns.frames_out.load(), msgs_ps, notes_ps,
                  cs.payloads ? double(cs.parse_ns) / double(cs.payloads) / 1000 : 0.0, lat_avg, cs.queue_lat_max_ms,
                  audio.is_open() ? audio.synth()->stats().voices.load() : 0,
                  audio.is_open() ? audio.synth()->stats().peak_voices.load() : 0,
                  (unsigned long long)(audio.is_open() ? audio.synth()->stats().steals.load() : 0),
                  audio.dsp_load() * 100,
                  audio.is_open() ? double(audio.synth()->stats().render_ns_max.load()) / 1000 : 0.0,
                  client.participants().size(), text.cache_size(),
                  text.hits() + text.misses() ? 100.0 * double(text.hits()) / double(text.hits() + text.misses()) : 0.0,
                  vis.size(), transpose, client.server_offset());
    const int wrap = int(S(560));
    auto sz = text.measure(Font::Small, buf, wrap);
    FRect r{float(W) - sz.w - S(20), float(H) - S(40) - sz.h - S(48), sz.w + S(12), sz.h + S(40)};
    batch.rrect(r, S(4), {0, 0, 0, 180});
    // frame time graph (last 600 frames, 33 ms full scale)
    const float gx = r.x + S(6), gy = r.y + r.h - S(4), gw = r.w - S(12);
    for (size_t i = 0; i < frame_ms_ring.size(); i++) {
      const float v = frame_ms_ring[(ring_pos + i) % frame_ms_ring.size()];
      const float hgt = std::min(1.f, v / 33.f) * S(28);
      const Rgba c = v > 17 ? Rgba{0xff, 0x55, 0x55, 255} : Rgba{0x55, 0xff, 0x88, 255};
      batch.rect(gx + gw * float(i) / float(frame_ms_ring.size()), gy - hgt, std::max(1.f, gw / 600.f), hgt, c);
    }
    batch.flush(ren);
    text.draw(Font::Small, buf, r.x + S(6), r.y + S(4), kWhite, wrap);
  }

  // ------------------------------------------------------------------ synthetic load
  void synthetic_tick(double now) {
    if (opt.synthetic_ppl <= 0) return;
    std::vector<ServerMsg> msgs;
    if (client.participants().empty()) {
      MsgCh ch;
      ch.ch.id = "synthetic load";
      ch.ch.settings.color = "#3b5054";
      ch.p = "me";
      ParticipantInfo me;
      me.id = me.user_id = "me";
      me.name = "You";
      me.color = "#ffffff";
      me.has_name = me.has_color = true;
      ch.ppl.push_back(me);
      for (int i = 0; i < opt.synthetic_ppl; i++) {
        ParticipantInfo p;
        p.id = p.user_id = "bot" + std::to_string(i);
        p.name = "Synthetic player " + std::to_string(i) + (i % 7 == 0 ? " ♪ ピアノ 😀" : "");
        char col[8];
        std::snprintf(col, sizeof col, "#%06x", unsigned(rng() & 0xFFFFFF));
        p.color = col;
        p.has_name = p.has_color = p.has_xy = true;
        p.x = float(rng() % 100);
        p.y = float(rng() % 100);
        ch.ppl.push_back(p);
      }
      msgs.emplace_back(std::move(ch));
      MsgTime t;
      t.t = now;
      msgs.emplace_back(t);
    }
    if (now >= synth_next_move) {  // every bot moves its cursor at 20 Hz
      synth_next_move = now + 50;
      const double t = std::fmod(now / 1000.0, 10000.0);
      for (int i = 0; i < opt.synthetic_ppl; i++) {
        MsgMouse m;
        m.id = "bot" + std::to_string(i);
        m.x = float(50 + 45 * std::sin(t * (0.5 + 0.03 * i) + i));
        m.y = float(50 + 45 * std::cos(t * (0.4 + 0.02 * i) + i * 1.7));
        msgs.emplace_back(std::move(m));
      }
    }
    // notes in 200 ms bundles like real clients
    if (opt.synthetic_nps > 0 && now >= synth_next_note) {
      const double span = synth_next_note ? now - synth_next_note + 200 : 200;
      synth_next_note = now + 200;
      synth_note_acc += opt.synthetic_nps * span / 1000.0;
      const int total = int(synth_note_acc);
      synth_note_acc -= total;
      const int per = std::max(1, total / std::max(1, opt.synthetic_ppl));
      for (int done = 0, i = 0; done < total; i = (i + 1) % opt.synthetic_ppl) {
        MsgNotes n;
        n.t = now + client.server_offset() - kTimingTarget + 50;  // play ~50 ms from now
        n.p = "bot" + std::to_string(i);
        for (int j = 0; j < per && done < total; j++, done++) {
          const uint8_t key = uint8_t(rng() % kNumKeys);
          n.n.push_back({key, false, float(rng() % 100) / 100.f, float(rng() % 190)});
          n.n.push_back({key, true, 0, float(rng() % 190 + 10)});
        }
        msgs.emplace_back(std::move(n));
      }
    }
    if (!msgs.empty()) client.inject(std::move(msgs), now);
  }

  // ------------------------------------------------------------------ frame
  void frame() {
    using clk = std::chrono::steady_clock;
    const auto f0 = clk::now();
    in.pressed = in.released = in.consumed = in.rpressed = false;
    in.wheel = 0;
    SDL_Event e;
    while (SDL_PollEvent(&e)) handle_event(e);

    // MIDI from the device thread
    MidiNote mn;
    while (midi.poll(mn)) {
      if (mn.key < 0) client.set_sustain(mn.on);
      else if (mn.on) {
        suppress_own_synth_ = mn.sounded;
        client.press(mn.key, mn.vel);
        suppress_own_synth_ = false;
      } else {
        client.release(mn.key);
      }
    }

    double now = Clock::ms();
    now_ms = now;
    anim_dt = last_frame_ms > 0 ? float(std::clamp((now - last_frame_ms) / 1000.0, 0.0, 0.1)) : 0.f;
    real_dt = anim_dt;
    if (prefs.reduce_motion) anim_dt = 1.f;  // every Smooth jumps straight to its target
    last_frame_ms = now;
    process_drops();
    if (audio.is_open()) audio.update();
    check_drop_load();
    if (spoiler_anim.size() > 512) spoiler_anim.clear();
    if (bounce_at.size() > 256)
      std::erase_if(bounce_at, [&](const auto& kv) { return now - kv.second > 1000; });
    synthetic_tick(now);
    client.update(now);
    midi_tick(now);
    discord_tick(now);
    hat_tick(now);
    draw_tick(now);
    if (prefs.cancel_dms && !dm_target.empty() && client.status() == MppClient::Status::Connected) {
      bool here = false;
      for (auto& up : client.participants())
        if (up->user_id == dm_target || up->id == dm_target) here = true;
      if (!here) {
        client.add_system_line("DM cancelled: " + dm_target_name + " left the room.");
        dm_target.clear();
      }
    }
    if (client.online() && client.channel().id != last_room) {
      last_room = client.channel().id;
      if (room_nav && room_hist_i >= 0 && room_hist_i < int(room_hist.size())) {
        room_hist[size_t(room_hist_i)] = last_room;  // the server may have sent us elsewhere
      } else if (room_hist_i < 0 || room_hist[size_t(room_hist_i)] != last_room) {
        room_hist.resize(size_t(room_hist_i + 1));
        room_hist.push_back(last_room);
        if (room_hist.size() > 100) room_hist.erase(room_hist.begin());
        room_hist_i = int(room_hist.size()) - 1;
      }
      room_nav = false;
    }
    if (!opt.open_panel.empty() && client.status() == MppClient::Status::Connected && now - run_start > 1500) {
      const std::string p = std::exchange(opt.open_panel, "");
      if (p == "rooms") {
        room_list_open = true;
        client.subscribe_room_list(true);
      } else if (p.rfind("settings", 0) == 0) {  // settings or settings:TAB
        open_modal(Modal::Settings);
        if (p.size() > 9) {  // a number or a tab name ("settings:appearance")
          const std::string t = p.substr(9);
          settings_tab = std::clamp(std::atoi(t.c_str()), 0, int(std::size(kSettingsTabs)) - 1);
          for (int i = 0; i < int(std::size(kSettingsTabs)); i++)
            if (SDL_strcasecmp(t.c_str(), kSettingsTabs[i]) == 0) settings_tab = i;
        }
      }
      else if (p == "newroom") open_modal(Modal::NewRoom);
      else if (p == "roomsettings") open_modal(Modal::RoomSettings);
      else if (p == "menu" && client.participants().size() > 1) {
        menu_participant = client.participants()[1]->id;
        menu_anchor = {S(60), S(8), S(80), S(24)};
      } else if (p == "sounds") {
        sound_list_open = true;
        sound_anchor_x = S(400);
        sf_files = AudioOut::find_soundfonts();
      } else if (p == "chat") {
        set_focus(&chat_input);
        chat_input = "typing a message ✍";
      } else if (p == "midi" && midi.available()) {
        show_midi(true);  // the sticky MIDI In/Out dialog
      }
    }
    midi.set_direct_allowed(!client.prevents_playing() && client.quota().points() > client.quota().max() / 4);

    // apply visual note events that are due
    while (!vis.empty() && vis.top().t <= now) {
      const VisEvent& v = vis.top();
      keys[v.key].add(v.t, v.c);
      bounce_at[v.src] = v.t;
      vis.pop();
    }
    const auto f1 = clk::now();

    // start open animations for anything that appeared since last frame
    if (room_list_open && !prev_room_open) room_open_t = now;
    if (sound_list_open && !prev_sound_open) sound_open_t = now;
    if (!menu_participant.empty() && menu_participant != prev_menu) menu_open_t = now;
    if (modal != Modal::None && modal != prev_modal) modal_open_t = now;
    if (modal == Modal::None && prev_modal != Modal::None) modal_close_t = now;
    if (modal != Modal::None) {
      modal_alpha = appear(modal_open_t, kModalFadeIn);
    } else if (modal_tex_ok && !prefs.reduce_motion) {
      const float t = float(std::clamp((now - modal_close_t) / kModalFadeOut, 0.0, 1.0));
      modal_alpha = (1 - t) * (1 - t);  // ease out
      if (t >= 1) modal_tex_ok = false;
    } else {
      modal_alpha = 0;
      modal_tex_ok = false;
    }
    prev_room_open = room_list_open;
    prev_sound_open = sound_list_open;
    prev_menu = menu_participant;
    prev_modal = modal;
    top_layer = modal != Modal::None                                             ? ModalL
                : (room_list_open || sound_list_open || more_open || !menu_participant.empty()) ? Popup
                                                                                   : Base;
    drawing_input(now_ms);  // Shift/Ctrl+drag: before the widgets and the piano see the press
    if (focus == &chat_input && !room_chat_on()) set_focus(nullptr);
    {  // fade the chat out/in over 250 ms when the room turns chat off/on (site: fadeOut(#chat, 250))
      const float want = room_chat_on() ? 1.f : 0.f;
      const float step = prefs.reduce_motion ? 1.f : anim_dt / 0.25f;
      room_chat_k = want > room_chat_k ? std::min(want, room_chat_k + step) : std::max(want, room_chat_k - step);
    }
    chat_open_anim.target = focus == &chat_input ? 100.f : 0.f;
    chat_open_anim.step(anim_dt);
    bg_fade1.update(room_color_target(), now, prefs.reduce_motion);
    bg_fade2.update(room_color2_target(), now, prefs.reduce_motion);
    layout();
    in.mx = raw_mx - view_off;  // main-view coordinates (the sidebar may have moved)
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    const bool docked = view_off > 0.5f;
    if (docked) {  // the chat sidebar, in window coordinates
      const float save = in.mx;
      in.mx = raw_mx;
      // the room's background as usual, with chat in a floating panel over it (like the dialogs)
      {
        const SDL_Rect sc{0, 0, int(view_off), H};
        SDL_SetRenderClipRect(ren, &sc);
        batch.rect(0, 0, view_off, float(H), room_color2());  // beyond the gradient's edge
        batch.flush(ren);
        draw_background(view_off);
        const FRect panel = sidebar_panel();
        batch.rrect({panel.x + S(2), panel.y + S(4), panel.w, panel.h}, S(10), {0, 0, 0, 60});  // shadow
        batch.rrect(panel, S(10), ui(Rgba{0x1c, 0x1c, 0x1e, 150}));
        batch.rring(panel, S(10), std::max(1.f, S(1)), ui(Rgba{0xff, 0xff, 0xff, 34}));
        batch.flush(ren);
        SDL_SetRenderClipRect(ren, nullptr);
      }
      if (chat_sidebar) sidebar_resize_handle();  // before chat, so the edge gets the click first
      SDL_Rect sc{0, 0, int(view_off), H};
      SDL_SetRenderClipRect(ren, &sc);
      if (room_chat_on()) draw_chat(now, true);
      else {
        const char* off = "Chat is off in this room";
        const auto os = text.measure(Font::Normal, off);
        text.draw(Font::Normal, off, std::max(S(12), (view_off - os.w) / 2), float(H) / 2 - os.h / 2,
                  Rgba{0xaa, 0xaa, 0xaa, 255});
      }
      SDL_SetRenderClipRect(ren, nullptr);
      if (chat_sidebar) {  // redraw the edge on top of the chat panel
        const bool hot = sidebar_drag || std::fabs(raw_mx - view_off) <= S(5);
        if (hot) {
          batch.rect(view_off - S(1.5f), 0, S(3), float(H), acc(uint8_t(sidebar_drag ? 220 : 150)));
          batch.flush(ren);
        }
      }
      if (modal_alpha > 0) {
        batch.rect(0, 0, view_off, float(H), {0, 0, 0, uint8_t(120 * modal_alpha)});
        batch.flush(ren);
      }
      in.mx = save;
      SDL_Rect vp{int(view_off), 0, W, H};
      SDL_SetRenderViewport(ren, &vp);
    }
    draw_background();
    draw_snow();
    // Widgets are drawn back to front but must receive clicks front to back:
    // popups/modals are drawn last yet own the click via top_layer.
    draw_piano_spun(now);  // fades out with "Hide piano"
    draw_dropped_crown(now, false);  // its click first: it's drawn on top below
    draw_corner_info();
    draw_names();
    draw_room_notice();  // under the cursors, like the site's z-order
    // cursors stay under the bottom bar (so a parked name tag can't hide a
    // button) and under open chat (so they don't cover messages)
    const bool chat_open = focus == &chat_input;
    if (chat_open && !docked) draw_cursors();
    {  // regular chat: slides down out of view as the sidebar opens, back up as it closes
      const float sbw = sidebar_width(float(full_W) * sidebar_frac);
      const float dock_k = std::clamp(view_off / std::max(1.f, sbw), 0.f, 1.f);
      if (dock_k < 0.999f) draw_chat_faded(now, dock_k * (float(H) - (py + wkh) + S(20)));
    }
    if (!chat_open || docked) draw_cursors();
    draw_bottom_bar();
    draw_dropped_crown(now, true);  // above the bar and cursors, like the site's
    draw_notifications(now);
    draw_drawings(now_ms);  // like the script's canvas: over the page, under popups here
    draw_room_list();
    draw_sound_list();
    draw_more_menu();
    draw_participant_menu();
    draw_modal_faded();
    draw_stats();
    draw_drop_overlay();

    // piano mouse playing: only when nothing above took the click
    if (in.pressed && !in.consumed && top_layer == Base) {
      float vel;
      // undo the spin so clicks land on the key under the pointer
      float hx = in.mx, hy = in.my;
      if (const float a = piano_spin_deg(); a != 0) {
        const float cx = px + pw / 2, cy = py + ph / 2, r = -a * float(M_PI) / 180.f;
        const float dx = hx - cx, dy = hy - cy;
        hx = cx + dx * std::cos(r) - dy * std::sin(r);
        hy = cy + dx * std::sin(r) + dy * std::cos(r);
      }
      int k = prefs.piano_hide ? -1 : piano_hit(hx, hy, &vel);
      if (k >= 0) {
        mouse_key = k;
        // same velocity as the keyboard: from the mouse's height on screen
        // (the site's velocityFromMouseY), not from where on the key you click
        vel = 0.1f + local_vel_y * 0.6f;
        client.press(k, vel);
        if (focus == &chat_input) set_focus(nullptr);  // playing closes chat, like clicking elsewhere
      } else if (focus == &chat_input && in.mx >= 0) {
        set_focus(nullptr);
      }
    }
    if (docked) SDL_SetRenderViewport(ren, nullptr);
    if (in.released && mouse_key >= 0) {
      client.release(mouse_key);
      mouse_key = -1;
    }
    const auto f2 = clk::now();
    if (want_shot) {
      want_shot = false;
      if (SDL_Surface* surf = SDL_RenderReadPixels(ren, nullptr)) {
        SDL_SaveBMP(surf, opt.screenshot.c_str());
        SDL_DestroySurface(surf);
      }
    }
    SDL_RenderPresent(ren);
    // pointer over links, arrow otherwise (only switch when it changes)
    if (cursor_hand && (want_hand != cursor_is_hand || want_resize != cursor_is_resize)) {
      SDL_SetCursor(want_resize && cursor_resize ? cursor_resize : want_hand ? cursor_hand : cursor_arrow);
      cursor_is_hand = want_hand;
      cursor_is_resize = want_resize;
    }
    want_hand = false;
    want_resize = false;
    text.end_frame();
    const auto f3 = clk::now();

    // stats
    const float ms = std::chrono::duration<float, std::milli>(f3 - f0).count();
    struct SetLast {  // the interval to the next frame starts here, after this one is recorded
      std::chrono::steady_clock::time_point& dst, v;
      ~SetLast() { dst = v; }
    } set_last{last_frame_start, f0};
    frame_ms_ring[ring_pos] = ms;
    ring_pos = (ring_pos + 1) % frame_ms_ring.size();
    frames++;
    prune_hover_anims();
    if (opt.bench_seconds > 0 && now - run_start >= 1000) {  // skip 1 s warmup
      bench_frames.push_back(ms);
      if (last_frame_start.time_since_epoch().count())
        bench_intervals.push_back(std::chrono::duration<float, std::milli>(f0 - last_frame_start).count());
      bench_update.push_back(std::chrono::duration<float, std::milli>(f1 - f0).count());
      bench_draw.push_back(std::chrono::duration<float, std::milli>(f2 - f1).count());
    }
    if (now - fps_t0 >= 1000) {
      if (opt.bench_seconds > 0 && (++bench_seconds_seen % 10) == 0)
        rss_timeline.push_back(double(proc_status_kb("RssAnon:")) / 1024.0);
      const double dt = (now - fps_t0) / 1000;
      fps = double(frames - fps_frames0) / dt;
      msgs_ps = double(client.stats().msgs - msgs0) / dt;
      notes_ps = double(client.stats().notes_in - notes0) / dt;
      fps_t0 = now;
      fps_frames0 = frames;
      msgs0 = client.stats().msgs;
      notes0 = client.stats().notes_in;
    }
    update_title();
  }

  bool suppress_own_synth_ = false;
  bool want_shot = false, shot_taken = false;
  double run_start = 0;
  int bench_seconds_seen = 0;
  std::vector<double> rss_timeline;  // RssAnon every 10 s during --bench

  void note(const Participant* p, int key, float vel, bool stop, double when, bool remote) {
    const bool own = p ? p->id == client.own_id() : true;
    // your other clients (same id, from the server) get their own synth voices,
    // so their note-offs can't cut notes you're holding here
    const uint32_t src = own && !remote ? kOwnSrc : own ? src_hash(p->id) ^ 0x5bd1e995u : src_hash(p->id);
    if (audio.is_open() && !(own && !remote && !stop && suppress_own_synth_))
      audio.synth()->post(0, {when, src, uint8_t(key), stop ? SynthEvent::Off : SynthEvent::On, vel});
    if (midi.has_outputs() && (!own || prefs.midi_out_own))  // like the site's MIDI out ("output own notes")
      midi_out_q.push({when, uint8_t(key), vel, !stop});
    if (stop) return;
    notes_scheduled++;
    const Rgba c = p ? p->color : hex_or(local_color, {0x77, 0x77, 0x77, 255});
    if (vis.size() < 200000) vis.push({when, c, uint8_t(key), own ? kOwnSrc : src});  // own badge bounces either way
    else notes_visual_dropped++;
  }

  // Live messages that mention you, or reply to you, flag the window when it
  // is in the background (like the site's tab title).
  void on_chat(const ChatLine& l) {
    if (l.system || l.history || is_me(l.author_id)) return;
    bool mentioned = false;
    for (const auto& sp : formatted(l))
      if ((sp.style & chatfmt::kMention) && is_me(sp.ref)) mentioned = true;
    const ChatLine* orig = l.reply_to.empty() ? nullptr : find_chat(l.reply_to);
    const bool replied = orig && is_me(orig->author_id);
    if (!mentioned && !replied) return;
    if (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) return;
    if (!prefs.flash_mention) return;
    title_alert_text = mentioned ? "You were mentioned!" : "You have received a reply!";
    title_alert = true;
    update_title();
    SDL_FlashWindow(win, SDL_FLASH_BRIEFLY);
  }

  // The site's tab titles (index.html, connection.ts, chat.ts): its page title
  // until connected, then "Piano (N)" for N people in the room ("Multiplayer
  // Piano" with nobody), and a mention/reply alert until the window is focused.
  static constexpr const char* kSiteTitle = "Multiplayer Piano - interactive piano!";
  bool title_was_online = false;
  void update_title() {
    std::string t;
    if (client.online()) title_was_online = true;
    if (title_alert) t = title_alert_text;
    else if (client.online()) {
      const size_t n = client.participants().size();
      t = n ? "Piano (" + std::to_string(n) + ")" : std::string("Multiplayer Piano");
    } else t = title_was_online ? "Multiplayer Piano" : kSiteTitle;
    if (t == title_shown) return;
    title_shown = std::move(t);
    SDL_SetWindowTitle(win, title_shown.c_str());
  }
  // window icon: the site's 512-piano.png (also the browser build's favicon)
  void set_window_icon() {
    if (site_dir.empty()) return;
    if (SDL_Surface* s = SDL_LoadPNG((site_dir + "/512-piano.png").c_str())) {
      SDL_SetWindowIcon(win, s);
      SDL_DestroySurface(s);
    }
  }

  // ------------------------------------------------------------------ report
  void write_report(double secs) {
    const auto& cs = client.stats();
    const auto& ns = client.net_stats();
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    const double cpu = double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                       double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    std::ostringstream o;
    char b[256];
    auto f = [&](const char* k, double v, bool last = false) {
      std::snprintf(b, sizeof b, "  \"%s\": %.4g%s\n", k, v, last ? "" : ",");
      o << b;
    };
    o << "{\n";
    f("seconds", secs);
    f("frames", double(frames));
    f("fps", double(bench_frames.size()) / std::max(0.001, secs - 1.0));
    f("frame_ms_p50", percentile(bench_frames, 0.5));
    f("frame_ms_p95", percentile(bench_frames, 0.95));
    f("frame_ms_p99", percentile(bench_frames, 0.99));
    f("frame_ms_max", bench_frames.empty() ? 0 : *std::max_element(bench_frames.begin(), bench_frames.end()));
    f("update_ms_p99", percentile(bench_update, 0.99));
    f("update_ms_max", bench_update.empty() ? 0 : *std::max_element(bench_update.begin(), bench_update.end()));
    f("draw_ms_p99", percentile(bench_draw, 0.99));
    f("frame_interval_ms_p50", percentile(bench_intervals, 0.5));
    f("frame_interval_ms_p99", percentile(bench_intervals, 0.99));
    f("frame_interval_ms_max", bench_intervals.empty() ? 0 : *std::max_element(bench_intervals.begin(), bench_intervals.end()));
    f("intervals_over_20ms", double(std::count_if(bench_intervals.begin(), bench_intervals.end(), [](float v) { return v > 20.f; })));
    f("intervals_over_33ms", double(std::count_if(bench_intervals.begin(), bench_intervals.end(), [](float v) { return v > 33.4f; })));
    f("frames_over_16_7ms", double(std::count_if(bench_frames.begin(), bench_frames.end(), [](float v) { return v > 16.7f; })));
    f("msgs_processed", double(cs.msgs));
    f("msgs_per_sec", double(cs.msgs) / secs);
    f("notes_in", double(cs.notes_in));
    f("notes_per_sec", double(cs.notes_in) / secs);
    f("notes_scheduled", double(notes_scheduled));
    f("mouse_msgs", double(cs.mouse_in));
    f("chat_msgs", double(cs.chat_in));
    f("payloads", double(cs.payloads));
    f("payload_mib", double(cs.payload_bytes) / 1048576.0);
    f("parse_us_per_payload", cs.payloads ? double(cs.parse_ns) / double(cs.payloads) / 1000 : 0);
    f("parse_mib_per_sec", cs.parse_ns ? double(cs.payload_bytes) / 1048576.0 / (double(cs.parse_ns) / 1e9) : 0);
    f("queue_latency_ms_avg", cs.queue_lat_n ? cs.queue_lat_sum_ms / double(cs.queue_lat_n) : 0);
    f("queue_latency_ms_max", cs.queue_lat_max_ms);
    f("note_msg_age_ms_avg", cs.note_age_n ? cs.note_age_sum_ms / double(cs.note_age_n) : 0);
    f("note_msg_age_ms_max", cs.note_age_max_ms);
    f("net_bytes_in", double(ns.bytes_in.load()));
    f("net_bytes_out", double(ns.bytes_out.load()));
    f("net_frames_out", double(ns.frames_out.load()));
    f("participants", double(client.participants().size()));
    if (audio.is_open()) {
      const auto& ss = audio.synth()->stats();
      f("synth_dsp_load_pct", audio.dsp_load() * 100);
      f("synth_block_us_max", double(ss.render_ns_max.load()) / 1000);
      f("synth_peak_voices", ss.peak_voices.load());
      f("synth_steals", double(ss.steals.load()));
      f("synth_dropped_events", double(ss.dropped_events.load()));
      f("bank_generate_ms", audio.bank().generate_ms());
      f("bank_mib", double(audio.bank().bytes()) / 1048576.0);
      f("sf2_load_ms", audio.load_ms());
      std::string sn;
      for (char ch : audio.sound_name())
        if (ch != '"' && ch != '\\' && static_cast<unsigned char>(ch) >= 0x20) sn += ch;
      o << "  \"sound\": \"" << sn << "\",\n";
    }
    f("text_cache_entries", double(text.cache_size()));
    f("text_cache_hit_pct", text.hits() + text.misses() ? 100.0 * double(text.hits()) / double(text.hits() + text.misses()) : 0);
    f("cpu_seconds", cpu);
    f("cpu_pct_of_one_core", cpu / secs * 100);
    f("rss_peak_mib", double(proc_status_kb("VmHWM:")) / 1024.0);
    f("rss_anon_mib", double(proc_status_kb("RssAnon:")) / 1024.0);
    o << "  \"rss_anon_timeline_mib\": [";
    for (size_t i = 0; i < rss_timeline.size(); i++) {
      std::snprintf(b, sizeof b, "%s%.1f", i ? ", " : "", rss_timeline[i]);
      o << b;
    }
    o << "]\n}\n";
    if (std::getenv("VIBEMPP_SMAPS")) {  // debug: biggest resident mappings
      std::ifstream sm("/proc/self/smaps");
      std::string line, cur;
      std::vector<std::pair<long, std::string>> maps;
      while (std::getline(sm, line)) {
        if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') < 16) cur = line;
        else if (line.rfind("Rss:", 0) == 0) maps.push_back({std::strtol(line.c_str() + 4, nullptr, 10), cur});
      }
      std::sort(maps.rbegin(), maps.rend());
      for (size_t i = 0; i < std::min<size_t>(15, maps.size()); i++)
        std::fprintf(stderr, "%8ld kB  %s\n", maps[i].first, maps[i].second.c_str());
    }
    if (opt.bench_out.empty()) std::fputs(o.str().c_str(), stdout);
    else std::ofstream(opt.bench_out) << o.str();
  }

  int run() {
#ifdef __EMSCRIPTEN__
    if (char* ua = web_user_agent()) {  // for challenges that ask for it (MppClient::answer_challenge)
      opt.net.browser_user_agent = ua;
      free(ua);
    }
#endif
    if (opt.persist) cfg.load();
    const bool token_given = !opt.net.token.empty();
    if (!token_given) opt.net.token = cfg.get("token");
    if (!opt.url_given && !cfg.get("url").empty()) opt.net.url = cfg.get("url");
    local_color = cfg.get("color", local_color);
    if (!init()) return 1;
    client.set_listener(self);
    client.add_system_line("Welcome to vibempp. Enter: chat · F3: stats · Space: sustain · arrows: transpose");
    if (opt.synthetic_ppl > 0) opt.offline = true;
    // the lobby, unless "Rejoin the last room on launch" is on (--room wins either way)
    if (opt.net.room.empty()) opt.net.room = prefs.rejoin_room ? cfg.get("room", "lobby") : "lobby";
    const bool interactive = opt.bench_seconds <= 0 && opt.synthetic_ppl == 0 && !opt.offline;
    const bool show_login = opt.login == 1 || (opt.login == -1 && interactive && !token_given);
    if (show_login) {
      client.set_options(opt.net);
      open_modal(Modal::Login);
      // agree first; the login screen comes back after
      if (is_mppnet(opt.net.url) && !antibot_acked()) require_ack(opt.net.url, [] {});
    } else if (!opt.offline) {
      client.set_options(opt.net);
      if (interactive) require_ack(opt.net.url, [this] { client.connect(client.options()); });
      else client.connect(opt.net);
    }
    else client.set_options(opt.net);  // remembered for "Go Online"
    show_stats = opt.stats;
    const double start = Clock::ms();
    run_start = start;
    fps_t0 = start;
#ifdef __EMSCRIPTEN__
    // the browser drives frames (requestAnimationFrame) and may close the tab at any
    // time: save whenever the page is hidden or unloaded
    emscripten_set_visibilitychange_callback(this, false, [](int, const EmscriptenVisibilityChangeEvent* e, void* p) {
      if (e->hidden) static_cast<Impl*>(p)->persist();
      return false;
    });
    emscripten_set_beforeunload_callback(this, [](int, const void*, void* p) -> const char* {
      static_cast<Impl*>(p)->persist();
      return nullptr;
    });
    static Impl* web_self = this;
    g_web_font_ready = [](const char* path) { web_self->text.add_font_file(path); };
    g_web_paste = [](const char* t) {  // into the focused text field, like Ctrl+V natively
      if (web_self->focus) web_self->edit.insert(*web_self->focus, t);
    };
    emscripten_set_main_loop_arg(&Impl::web_frame, this, 0, true);  // does not return
#endif
    while (running) {
      if (!opt.screenshot.empty() && !shot_taken && opt.bench_seconds > 0 &&
          Clock::ms() - start >= opt.bench_seconds * 1000 - 300) {
        want_shot = shot_taken = true;
      }
      frame();
      if (prefs.fps_cap > 0) {  // frame rate limit (Settings → Performance)
        static double next = 0;
        const double period = 1000.0 / prefs.fps_cap, t = Clock::ms();
        if (next < t - period) next = t;
        next += period;
        if (next > t) SDL_DelayPrecise(Uint64((next - t) * 1e6));
      }
      if (opt.bench_seconds > 0 && Clock::ms() - start >= opt.bench_seconds * 1000) break;
    }
    if (opt.bench_seconds > 0) write_report((Clock::ms() - start) / 1000);
    return finish();
  }
  // what is saved at exit (and, in the browser, whenever the page is hidden or closed)
  void persist() {
    if (audio.is_open()) cfg.set("volume", std::to_string(audio.synth()->volume()));
    cfg.set("color", local_color);
    save_prefs();
    if (opt.persist) cfg.save();
  }
#ifdef __EMSCRIPTEN__
  // The browser calls this once per animation frame instead of a loop.
  static void web_frame(void* p) {
    auto* d = static_cast<Impl*>(p);
    d->frame();
    if (!d->running) {  // "Quit": save and stop drawing (a page can't close itself)
      emscripten_cancel_main_loop();
      d->finish();
    }
  }
#endif
  int finish() {
    persist();
    midi.close_all();
    audio.close();
    client.go_offline();
    text.shutdown();
    free_site_images();
    if (modal_tex) SDL_DestroyTexture(modal_tex);
    if (snow_tex) SDL_DestroyTexture(snow_tex);
    for (auto& sr : key_shadow)
      if (sr.tex) SDL_DestroyTexture(sr.tex);
    for (auto& [n, im] : icons) SDL_DestroyTexture(im.t);
    for (auto& [n, im] : hat_tex)
      if (im.t) SDL_DestroyTexture(im.t);
    if (piano_tex) SDL_DestroyTexture(piano_tex);
    SDL_DestroyRenderer(ren);
    if (cursor_hand) SDL_DestroyCursor(cursor_hand);
    if (cursor_arrow) SDL_DestroyCursor(cursor_arrow);
    if (cursor_resize) SDL_DestroyCursor(cursor_resize);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
  }
};

App::App() : d_(std::make_unique<Impl>()) { d_->self = this; }

#ifdef __EMSCRIPTEN__
// Called by the page (shell.html) when a font it downloaded in the background
// has been written to the virtual file system.
extern "C" EMSCRIPTEN_KEEPALIVE void vibempp_font_ready(const char* path) {
  if (g_web_font_ready) g_web_font_ready(path);
}
// Called by the page with pasted text (its paste event, or the clipboard API).
extern "C" EMSCRIPTEN_KEEPALIVE void vibempp_paste(const char* text) {
  if (g_web_paste) g_web_paste(text);
}
#endif
App::~App() = default;

int App::run(AppOptions opt) {
  d_->opt = std::move(opt);
  return d_->run();
}

void App::on_note(const Participant* p, int key, float vel, bool stop, double when_ms, bool remote) {
  d_->note(p, key, vel, stop, when_ms, remote);
}

void App::on_chat(const ChatLine& line) { d_->on_chat(line); }

void App::on_notification(const MsgNotification& n) {
  // duration <= 0 on the site means "until closed"; keep those up for 10 minutes
  const double ms = n.duration <= 0 ? 600000.0 : std::clamp(n.duration, 1000.0, 600000.0);
  d_->notify(n.title, n.text, ms, n.id, n.target, n.cls == "short");
}

void App::on_token(const std::string& token) {
  if (!d_->remember_token) return;
  d_->cfg.set("token", token);
  if (d_->opt.persist) d_->cfg.save();
}

void App::on_custom(const std::string& from, const std::string& data_json) { d_->on_custom(from, data_json); }

void App::on_channel() {
  // remember the last room (used at launch when "Rejoin the last room" is on)
  if (!d_->client.channel().id.empty()) d_->cfg.set("room", d_->client.channel().id);
  d_->part_channel();
  d_->broadcast_hat();  // like the hats script: tell the room on (re)join
}

void App::on_participant_left(const Participant& p) { d_->part_left(p); }

}  // namespace mpp
