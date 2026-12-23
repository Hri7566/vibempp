#include "app/text.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#ifdef VIBEMPP_HAVE_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif

#include <cmath>
#include <algorithm>
#include <filesystem>

namespace mpp {

namespace {
const char* kRegular[] = {
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
};
const char* kBold[] = {
    "/usr/share/fonts/noto/NotoSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
};
const char* kItalic[] = {
    "/usr/share/fonts/noto/NotoSans-Italic.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Oblique.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Oblique.ttf",
};
const char* kBoldItalic[] = {
    "/usr/share/fonts/noto/NotoSans-BoldItalic.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-BoldOblique.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf",
};
const char* kMono[] = {
    "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
};
// Fallbacks for names/chat in other scripts and symbol-heavy names.
const char* kFallbacks[] = {
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansMath-Regular.ttf",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto/NotoSansArabic-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansHebrew-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansThai-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansDevanagari-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansArmenian-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansGeorgian-Regular.ttf",
};
const char* kEmoji[] = {
    "/usr/share/fonts/noto/NotoColorEmoji.ttf",
    "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
};

// Decodes one UTF-8 code point at s[i]; advances i. Invalid bytes -> U+FFFD.
uint32_t next_cp(std::string_view s, size_t& i) {
  const unsigned char c = static_cast<unsigned char>(s[i]);
  const int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
  if (n <= 0) {
    i++;
    return n == 0 ? c : 0xFFFD;
  }
  if (i + size_t(n) >= s.size()) {  // truncated sequence
    i = s.size();
    return 0xFFFD;
  }
  uint32_t cp = n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
  for (int k = 1; k <= n; k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + size_t(k)]) & 0x3F);
  i += size_t(n) + 1;
  return cp;
}
// Width of `t` in `font`, counting trailing spaces (SDL_ttf's measurement
// leaves trailing whitespace out, which would eat the space before a styled run).
int string_width(TTF_Font* font, std::string_view t) {
  size_t n = t.size();
  int spaces = 0;
  while (n > 0 && t[n - 1] == ' ') n--, spaces++;
  int w = 0, h = 0;
  if (n) TTF_GetStringSize(font, t.data(), n, &w, &h);
  if (spaces) {
    int adv = 0;
    if (TTF_GetGlyphMetrics(font, ' ', nullptr, nullptr, nullptr, nullptr, &adv)) w += spaces * adv;
  }
  return w;
}

constexpr float kPt[int(Font::Count)] = {9.5f, 11.f, 11.f, 14.f, 11.f, 11.f, 10.5f, 19.f};

template <size_t N>
std::string first_existing(const char* const (&list)[N]) {
  for (auto* p : list)
    if (std::filesystem::exists(p)) return p;
  return {};
}
}  // namespace

bool Text::init(SDL_Renderer* r, const std::string& font_override, float scale) {
  ren_ = r;
  scale_ = scale;
  if (!TTF_Init()) return false;
  engine_ = TTF_CreateRendererTextEngine(r);
  if (!engine_) return false;
  primary_regular_ = !font_override.empty() ? font_override : first_existing(kRegular);
  primary_bold_ = !font_override.empty() ? font_override : first_existing(kBold);
  if (primary_bold_.empty()) primary_bold_ = primary_regular_;
  if (primary_regular_.empty()) {
    SDL_Log("vibempp: no usable font found; pass --font /path/to/font.ttf");
    return false;
  }
  italic_ = font_override.empty() ? first_existing(kItalic) : "";
  bold_italic_ = font_override.empty() ? first_existing(kBoldItalic) : "";
  mono_ = first_existing(kMono);
  for (auto* p : kFallbacks)
    if (p != primary_regular_ && std::filesystem::exists(p)) fallback_paths_.push_back({p, 0});
  emoji_path_ = first_existing(kEmoji);
  open_fonts();
  return fonts_[0] != nullptr;
}

void Text::open_fonts() {
  for (int i = 0; i < int(Font::Count); i++) {
    // missing italic faces fall back to synthetic styles on the regular/bold face
    std::string path = primary_regular_;
    int synth = TTF_STYLE_NORMAL;
    switch (Font(i)) {
      case Font::Bold:
      case Font::Huge: path = primary_bold_; break;
      case Font::Italic:
        if (!italic_.empty()) path = italic_;
        else synth = TTF_STYLE_ITALIC;
        break;
      case Font::BoldItalic:
        if (!bold_italic_.empty()) path = bold_italic_;
        else path = primary_bold_, synth = TTF_STYLE_ITALIC;
        break;
      case Font::Mono:
        if (!mono_.empty()) path = mono_;
        break;
      default: break;
    }
    TTF_Font* f = TTF_OpenFont(path.c_str(), kPt[i] * scale_ * 96.f / 72.f);
    if (!f) continue;
    TTF_SetFontHinting(f, TTF_HINTING_LIGHT);
    if (synth != TTF_STYLE_NORMAL) TTF_SetFontStyle(f, synth);
    owned_.push_back(f);
    for (auto& fp : fallback_paths_) {
      if (TTF_Font* fb = open_face(fp, kPt[i] * scale_ * 96.f / 72.f)) {
        TTF_AddFallbackFont(f, fb);
        owned_.push_back(fb);
      }
    }
    fonts_[i] = f;
    line_h_[i] = float(TTF_GetFontLineSkip(f));
  }
  if (!emoji_path_.empty()) emoji_font_ = TTF_OpenFont(emoji_path_.c_str(), 109);  // bitmap strike size
}

void Text::close_fonts() {
  flush_cache();
  for (int i = 0; i < int(Font::Count); i++)
    if (fonts_[i]) TTF_ClearFallbackFonts(fonts_[i]);
  for (auto* f : owned_) TTF_CloseFont(f);
  owned_.clear();
  for (auto& f : fonts_) f = nullptr;
  if (emoji_font_) TTF_CloseFont(emoji_font_);
  emoji_font_ = nullptr;
  emoji_class_.clear();
}

void Text::destroy(Entry& e) {
  if (e.text) TTF_DestroyText(e.text);
  for (auto& p : e.pieces)
    if (p.text) TTF_DestroyText(p.text);
  e = {};
}

void Text::flush_cache() {
  for (auto& [k, e] : cache_) destroy(e);
  cache_.clear();
  for (auto& [cp, t] : emoji_tex_) SDL_DestroyTexture(t);
  emoji_tex_.clear();
}

TTF_Font* Text::open_face(const FallbackFace& f, float pt) const {
  if (f.index == 0) return TTF_OpenFont(f.path.c_str(), pt);
  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, f.path.c_str());
  SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, pt);
  SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, f.index);
  TTF_Font* font = TTF_OpenFontWithProperties(props);
  SDL_DestroyProperties(props);
  return font;
}

bool Text::covered(uint32_t cp) const {
  for (TTF_Font* f : owned_)
    if (TTF_FontHasGlyph(f, cp)) return true;
  return emoji_font_ && TTF_FontHasGlyph(emoji_font_, cp);
}

void Text::add_font_file(const std::string& path) {
  if (path.find("Emoji") != std::string::npos) {
    if (emoji_font_) return;
    emoji_font_ = TTF_OpenFont(path.c_str(), 109);  // bitmap strike size
    if (!emoji_font_) {
      SDL_Log("vibempp: not a usable font, ignored: %s (%s)", path.c_str(), SDL_GetError());
      return;
    }
    emoji_path_ = path;
  } else {
    for (auto& f : fallback_paths_)
      if (f.path == path) return;
    const FallbackFace face{path, 0};
    if (TTF_Font* probe = open_face(face, 12)) {  // only fonts that open are added
      TTF_CloseFont(probe);
    } else {
      SDL_Log("vibempp: not a usable font, ignored: %s (%s)", path.c_str(), SDL_GetError());
      return;
    }
    fallback_paths_.push_back(face);
    for (int k = 0; k < int(Font::Count); k++) {
      if (!fonts_[k]) continue;
      if (TTF_Font* fb = open_face(face, kPt[k] * scale_ * 96.f / 72.f)) {
        TTF_AddFallbackFont(fonts_[k], fb);
        owned_.push_back(fb);
      }
    }
  }
  // characters nothing covered before get another look, and text is laid out again
  std::erase_if(cp_checked_, [](const auto& kv) { return !kv.second; });
  emoji_class_.clear();
  pending_flush_ = true;
  SDL_Log("vibempp: font added: %s", path.c_str());
}

// Asks fontconfig for an installed font with this character and adds it as a
// fallback to every style. True if one was added.
bool Text::add_fallback_for(uint32_t cp) {
#ifdef VIBEMPP_HAVE_FONTCONFIG
  if (fallback_paths_.size() >= 48) return false;  // enough is enough
  static bool fc_ok = FcInit();
  if (!fc_ok) return false;
  FcPattern* pat = FcPatternCreate();
  FcCharSet* cs = FcCharSetCreate();
  FcCharSetAddChar(cs, cp);
  FcPatternAddCharSet(pat, FC_CHARSET, cs);
  FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
  FcConfigSubstitute(nullptr, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult res;
  FcFontSet* set = FcFontSort(nullptr, pat, FcFalse, nullptr, &res);
  bool added = false;
  for (int i = 0; set && i < set->nfont && !added; i++) {
    FcCharSet* fcs = nullptr;
    FcChar8* file = nullptr;
    int index = 0;
    if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &fcs) != FcResultMatch || !FcCharSetHasChar(fcs, cp)) continue;
    if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) != FcResultMatch) continue;
    FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &index);
    const FallbackFace face{reinterpret_cast<const char*>(file), long(index & 0xffff)};
    // colour-bitmap fonts can't be outline fallbacks (emoji have their own path)
    if (face.path.find("Emoji") != std::string::npos) continue;
    bool dup = false;
    for (auto& f : fallback_paths_) dup |= f.path == face.path && f.index == face.index;
    if (dup) continue;
    // must actually load and carry the glyph through SDL_ttf
    TTF_Font* probe = open_face(face, 12);
    const bool ok = probe && TTF_FontHasGlyph(probe, cp);
    if (probe) TTF_CloseFont(probe);
    if (!ok) continue;
    fallback_paths_.push_back(face);
    for (int k = 0; k < int(Font::Count); k++) {
      if (!fonts_[k]) continue;
      if (TTF_Font* fb = open_face(face, kPt[k] * scale_ * 96.f / 72.f)) {
        TTF_AddFallbackFont(fonts_[k], fb);
        owned_.push_back(fb);
      }
    }
    SDL_Log("vibempp: font fallback for U+%04X: %s", unsigned(cp), face.path.c_str());
    added = true;
  }
  if (set) FcFontSetDestroy(set);
  FcCharSetDestroy(cs);
  FcPatternDestroy(pat);
  return added;
#elif defined(__EMSCRIPTEN__)
  // No fontconfig in the browser: look through the fonts bundled with the page.
  if (fallback_paths_.size() >= 48) return false;
  static std::vector<std::string> bundled = [] {
    std::vector<std::string> v;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/usr/share/fonts/noto", ec))
      v.push_back(e.path().string());
    std::sort(v.begin(), v.end());
    return v;
  }();
  for (const auto& path : bundled) {
    if (path.find("Emoji") != std::string::npos || path == primary_regular_) continue;
    bool dup = false;
    for (auto& f : fallback_paths_) dup |= f.path == path;
    if (dup) continue;
    TTF_Font* probe = open_face({path, 0}, 12);
    const bool ok = probe && TTF_FontHasGlyph(probe, cp);
    if (probe) TTF_CloseFont(probe);
    if (!ok) continue;
    add_font_file(path);
    return true;
  }
  return false;
#else
  (void)cp;
  return false;
#endif
}

// Before laying out new text: find fonts for any characters nothing covers.
// Layouts already handed out this frame stay valid; the cache is refreshed at
// the start of the next one so they pick up the new font.
void Text::ensure_coverage(std::string_view s) {
  for (size_t i = 0; i < s.size();) {
    if (static_cast<unsigned char>(s[i]) < 0x80) {
      i++;
      continue;
    }
    const uint32_t cp = next_cp(s, i);
    if (cp < 0xA0 || cp == 0xFFFD || cp == 0xFE0F || cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F)) continue;
    if (cp_checked_.count(cp)) continue;
    if (covered(cp)) {
      cp_checked_[cp] = true;
      continue;
    }
    if (lookups_this_frame_ >= 8) return;  // a flood of odd characters stays cheap; the rest next time
    lookups_this_frame_++;
    const bool found = add_fallback_for(cp);
    cp_checked_[cp] = found;
    if (found) {
      pending_flush_ = true;
      emoji_class_.clear();  // coverage changed
    }
  }
}

bool Text::is_emoji_only(uint32_t cp) {
  if (cp < 0x2000 || !emoji_font_) return false;
  auto it = emoji_class_.find(cp);
  if (it != emoji_class_.end()) return it->second;
  bool covered = false;
  for (TTF_Font* f : owned_)  // primary + outline fallbacks
    if (TTF_FontHasGlyph(f, cp)) {
      covered = true;
      break;
    }
  const bool r = !covered && TTF_FontHasGlyph(emoji_font_, cp);
  emoji_class_[cp] = r;
  return r;
}

#ifdef __EMSCRIPTEN__
// The browser draws emoji: the FreeType of Emscripten's port can't read colour
// bitmap fonts (no PNG support). The page's emoji font is used (Noto Color Emoji,
// Apple Color Emoji, Segoe UI Emoji...); the bundled font still decides which
// characters are emoji. Returns size*size RGBA pixels (malloc'd).
EM_JS(uint8_t*, web_emoji_rgba, (uint32_t cp, int size), {
  if (!Module.emojiCanvas) {
    Module.emojiCanvas = typeof OffscreenCanvas !== "undefined" ? new OffscreenCanvas(size, size)
                                                                 : Object.assign(document.createElement("canvas"), { width: size, height: size });
  }
  const g = Module.emojiCanvas.getContext("2d", { willReadFrequently: true });
  g.clearRect(0, 0, size, size);
  g.font = Math.round(size * 0.82) + 'px "Noto Color Emoji", "Apple Color Emoji", "Segoe UI Emoji", "Twemoji Mozilla", sans-serif';
  g.textAlign = "center";
  g.textBaseline = "middle";
  g.fillText(String.fromCodePoint(cp), size / 2, size * 0.54);
  const d = g.getImageData(0, 0, size, size).data;
  const p = _malloc(d.length);
  HEAPU8.set(d, p);
  return p;
});
#endif

SDL_Texture* Text::emoji_texture(uint32_t cp) {
  auto it = emoji_tex_.find(cp);
  if (it != emoji_tex_.end()) return it->second;
  SDL_Texture* t = nullptr;
#ifdef __EMSCRIPTEN__
  constexpr int kSize = 128;  // like the bitmap font's 128 px strike
  if (uint8_t* px = web_emoji_rgba(cp, kSize)) {
    if (SDL_Surface* surf = SDL_CreateSurfaceFrom(kSize, kSize, SDL_PIXELFORMAT_RGBA32, px, kSize * 4)) {
      t = SDL_CreateTextureFromSurface(ren_, surf);
      if (t) SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
      SDL_DestroySurface(surf);
    }
    free(px);
  }
  emoji_tex_[cp] = t;
  return t;
#endif
  if (SDL_Surface* surf = TTF_RenderGlyph_Blended(emoji_font_, cp, SDL_Color{255, 255, 255, 255})) {
    t = SDL_CreateTextureFromSurface(ren_, surf);
    if (t) SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    SDL_DestroySurface(surf);
  }
  emoji_tex_[cp] = t;
  return t;
}

void Text::layout_composite(Font f, std::string_view s, int wrap, Entry& e) {
  TTF_Font* font = fonts_[int(f)];
  const float lh = line_h_[int(f)];
  const float em = std::round(lh * 0.92f);
  // tokens: words (split after spaces) and single emoji
  struct Tok {
    std::string_view str;
    uint32_t emoji;  // 0 = text
    float w;
  };
  std::vector<Tok> toks;
  size_t i = 0, start = 0;
  auto flush_text = [&](size_t end) {
    if (end > start) {
      std::string_view t = s.substr(start, end - start);
      toks.push_back({t, 0, float(string_width(font, t))});
    }
  };
  while (i < s.size()) {
    const size_t at = i;
    const uint32_t cp = next_cp(s, i);
    if (cp == 0xFE0F || cp == 0x200D) {  // variation selector / ZWJ: zero width
      flush_text(at);
      start = i;
    } else if (is_emoji_only(cp)) {
      flush_text(at);
      toks.push_back({s.substr(at, i - at), cp, em});
      start = i;
    } else if (cp == ' ' && wrap > 0) {
      flush_text(i);  // keep the space with the preceding word
      start = i;
    }
  }
  flush_text(s.size());

  float x = 0, y = 0, maxw = 0;
  std::string run;  // consecutive text tokens on one line become one TTF_Text
  float run_x = 0;
  auto emit_run = [&] {
    if (run.empty()) return;
    Piece p;
    p.text = TTF_CreateText(engine_, font, run.data(), run.size());
    int w = 0, h = 0;
    if (p.text) TTF_GetTextSize(p.text, &w, &h);
    p.x = run_x;
    p.y = y;
    p.w = float(w);
    p.h = float(h);
    e.pieces.push_back(p);
    run.clear();
  };
  for (const Tok& t : toks) {
    if (wrap > 0 && x > 0 && x + t.w > float(wrap)) {
      emit_run();
      maxw = std::max(maxw, x);
      x = 0;
      y += lh;
    }
    if (t.emoji) {
      emit_run();
      Piece p;
      p.emoji = emoji_texture(t.emoji);
      p.x = x;
      p.y = y + (lh - em) / 2;
      p.w = p.h = em;
      e.pieces.push_back(p);
    } else {
      if (run.empty()) run_x = x;
      run.append(t.str);
    }
    x += t.w;
  }
  emit_run();
  maxw = std::max(maxw, x);
  e.size = {maxw, y + lh};
}

void Text::layout_rich(const std::vector<RichSpan>& spans, int wrap, Entry& e) {
  const float lh = line_h_[int(Font::Normal)];
  const float em = std::round(lh * 0.92f);
  struct Tok {
    std::string_view str;
    uint32_t emoji;  // 0 = text
    bool newline;
    int span;
    float w;
    int spacer = 0;  // 1: space before a padded span, 2: after it
  };
  std::vector<Tok> toks;
  for (int si = 0; si < int(spans.size()); si++) {
    const std::string_view s = spans[size_t(si)].text;
    const float pad = spans[size_t(si)].pad;
    if (pad > 0) toks.push_back({{}, 0, false, si, pad, 1});
    TTF_Font* font = fonts_[int(spans[size_t(si)].font)];
    if (!font) font = fonts_[int(Font::Normal)];
    size_t i = 0, start = 0;
    auto flush = [&](size_t end) {
      std::string_view t = s.substr(start, end - start);
      while (!t.empty()) {
        const int w = string_width(font, t);
        if (wrap <= 0 || w <= wrap) {
          toks.push_back({t, 0, false, si, float(w)});
          break;
        }
        // a single word wider than the line (long URL): hard-break it
        int mw = 0;
        size_t fit = 0;
        TTF_MeasureString(font, t.data(), t.size(), wrap, &mw, &fit);
        if (fit == 0) fit = 1;
        while (fit < t.size() && (static_cast<unsigned char>(t[fit]) & 0xC0) == 0x80) fit++;
        toks.push_back({t.substr(0, fit), 0, false, si, float(mw)});
        t.remove_prefix(fit);
      }
    };
    while (i < s.size()) {
      const size_t at = i;
      const uint32_t cp = next_cp(s, i);
      if (cp == '\n') {
        flush(at);
        toks.push_back({{}, 0, true, si, 0});
        start = i;
      } else if (cp == 0xFE0F || cp == 0x200D) {
        flush(at);
        start = i;
      } else if (is_emoji_only(cp)) {
        flush(at);
        toks.push_back({s.substr(at, i - at), cp, false, si, em});
        start = i;
      } else if (cp == ' ') {
        flush(i);  // the space stays with the preceding word
        start = i;
      }
    }
    flush(s.size());
    if (pad > 0) toks.push_back({{}, 0, false, si, pad, 2});
  }

  float x = 0, y = 0, maxw = 0;
  std::string run;
  float run_x = 0;
  int run_span = -1;
  auto emit_run = [&] {
    if (run.empty()) return;
    TTF_Font* font = fonts_[int(spans[size_t(run_span)].font)];
    if (!font) font = fonts_[int(Font::Normal)];
    Piece p;
    p.text = TTF_CreateText(engine_, font, run.data(), run.size());
    int w = 0, h = 0;
    if (p.text) TTF_GetTextSize(p.text, &w, &h);
    p.x = run_x;
    p.w = float(w);
    p.h = float(h);
    p.y = y + (lh - p.h) / 2;
    p.span = run_span;
    e.pieces.push_back(p);
    run.clear();
  };
  auto newline = [&] {
    emit_run();
    maxw = std::max(maxw, x);
    x = 0;
    y += lh;
  };
  for (const Tok& t : toks) {
    if (t.newline) {
      newline();
      continue;
    }
    if (t.spacer) {  // padding: ends the current run; a leading one may wrap with its span
      emit_run();
      if (t.spacer == 1 && wrap > 0 && x > 0 && x + t.w > float(wrap)) newline();
      x += t.w;
      continue;
    }
    if (wrap > 0 && x > 0 && x + t.w > float(wrap)) newline();
    if (t.emoji) {
      emit_run();
      Piece p;
      p.emoji = emoji_texture(t.emoji);
      p.x = x;
      p.y = y + (lh - em) / 2;
      p.w = p.h = em;
      p.span = t.span;
      e.pieces.push_back(p);
    } else {
      if (!run.empty() && t.span != run_span) emit_run();
      if (run.empty()) {
        run_x = x;
        run_span = t.span;
      }
      run.append(t.str);
    }
    x += t.w;
  }
  emit_run();
  maxw = std::max(maxw, x);
  e.size = {maxw, y + lh};
}

const std::vector<Text::Piece>& Text::rich(const std::vector<RichSpan>& spans, int wrap, Size* size) {
  key_.clear();
  key_.push_back('R');
  key_.append(reinterpret_cast<const char*>(&wrap), sizeof wrap);
  for (const RichSpan& sp : spans) {
    const uint32_t n = uint32_t(sp.text.size());
    key_.push_back(char(sp.font));
    key_.append(reinterpret_cast<const char*>(&sp.pad), sizeof sp.pad);
    key_.append(reinterpret_cast<const char*>(&n), sizeof n);
    key_.append(sp.text);
  }
  auto it = cache_.find(key_);
  if (it == cache_.end()) {
    misses_++;
    for (const RichSpan& sp : spans) ensure_coverage(sp.text);
    Entry e;
    layout_rich(spans, wrap, e);
    it = cache_.emplace(key_, std::move(e)).first;
  } else {
    hits_++;
  }
  it->second.last_used = frame_;
  if (size) *size = it->second.size;
  return it->second.pieces;
}

// The automatic shadow for text of color c: by default like the site's
// `text-shadow: #444 1px 1px`, whatever the text color.
static Rgba shadow_for(Rgba c, Rgba rgb, float k) {
  return {rgb.r, rgb.g, rgb.b, uint8_t(std::clamp(float(c.a) * k, 0.f, 255.f))};
}

void Text::draw_piece(const Piece& p, float x, float y, Rgba c, bool shadow) {
  if (auto_shadow && shadow_k > 0 && !shadow && p.text && c.a > 0) {
    const float o = std::max(1.f, std::round(scale_));
    const Rgba sc = shadow_for(c, shadow_rgb, shadow_k);
    TTF_SetTextColor(p.text, sc.r, sc.g, sc.b, sc.a);
    TTF_DrawRendererText(p.text, std::round(x + p.x + o), std::round(y + p.y + o));
  }
  if (p.text) {
    TTF_SetTextColor(p.text, c.r, c.g, c.b, c.a);
    TTF_DrawRendererText(p.text, std::round(x + p.x), std::round(y + p.y));
  } else if (p.emoji && !shadow) {
    SDL_SetTextureAlphaMod(p.emoji, c.a);
    SDL_FRect dst{std::round(x + p.x), std::round(y + p.y), p.w, p.h};
    SDL_RenderTexture(ren_, p.emoji, nullptr, &dst);
  }
}

void Text::set_scale(float scale) {
  if (scale == scale_) return;
  scale_ = scale;
  close_fonts();
  open_fonts();
}

void Text::shutdown() {
  close_fonts();
  if (engine_) TTF_DestroyRendererTextEngine(engine_);
  engine_ = nullptr;
  TTF_Quit();
}

Text::Entry& Text::get(Font f, std::string_view s, int wrap) {
  key_.clear();
  key_.push_back(char('0' + int(f)));
  key_.append(reinterpret_cast<const char*>(&wrap), sizeof wrap);
  key_.append(s);
  auto it = cache_.find(key_);
  if (it != cache_.end()) {
    hits_++;
    it->second.last_used = frame_;
    return it->second;
  }
  misses_++;
  ensure_coverage(s);
  Entry e;
  bool composite = false;
  if (emoji_font_) {
    for (size_t i = 0; i < s.size();) {
      if (static_cast<unsigned char>(s[i]) < 0x80) {
        i++;
        continue;
      }
      if (is_emoji_only(next_cp(s, i))) {
        composite = true;
        break;
      }
    }
  }
  if (composite) {
    layout_composite(f, s, wrap, e);
  } else if ((e.text = TTF_CreateText(engine_, fonts_[int(f)], s.data(), s.size()))) {
    if (wrap > 0) TTF_SetTextWrapWidth(e.text, wrap);
    int w = 0, h = 0;
    TTF_GetTextSize(e.text, &w, &h);
    e.size = {float(w), float(h)};
  }
  e.last_used = frame_;
  return cache_.emplace(key_, e).first->second;
}

Text::Size Text::measure(Font f, std::string_view s, int wrap) {
  if (s.empty()) return {0, line_h_[int(f)]};
  return get(f, s, wrap).size;
}

float Text::px_size(Font f) const { return kPt[int(f)] * scale_ * 96.f / 72.f; }

SDL_Texture* Text::render_texture(Font f, std::string_view s, int* w, int* h) {
  TTF_Font* font = fonts_[int(f)] ? fonts_[int(f)] : fonts_[int(Font::Normal)];
  if (!font || s.empty()) return nullptr;
  ensure_coverage(s);
  SDL_Surface* surf = TTF_RenderText_Blended(font, s.data(), s.size(), SDL_Color{255, 255, 255, 255});
  if (!surf) return nullptr;
  SDL_Texture* t = SDL_CreateTextureFromSurface(ren_, surf);
  if (t) {
    *w = surf->w;
    *h = surf->h;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  }
  SDL_DestroySurface(surf);
  return t;
}

Text::Size Text::draw(Font f, std::string_view s, float x, float y, Rgba c, int wrap, bool shadow) {
  if (s.empty()) return {0, line_h_[int(f)]};
  if (auto_shadow && shadow_k > 0 && !shadow && c.a > 0) {
    const float o = std::max(1.f, std::round(scale_));
    auto_shadow = false;
    draw(f, s, x + o, y + o, shadow_for(c, shadow_rgb, shadow_k), wrap, true);
    auto_shadow = true;
  }
  Entry& e = get(f, s, wrap);
  if (e.text) {
    TTF_SetTextColor(e.text, c.r, c.g, c.b, c.a);
    TTF_DrawRendererText(e.text, std::round(x), std::round(y));
  }
  for (const Piece& p : e.pieces) {
    if (p.text) {
      TTF_SetTextColor(p.text, c.r, c.g, c.b, c.a);
      TTF_DrawRendererText(p.text, std::round(x + p.x), std::round(y + p.y));
    } else if (p.emoji) {
      // emoji keep their own colors; only alpha follows the text
      if (shadow) continue;
      SDL_SetTextureAlphaMod(p.emoji, c.a);
      SDL_FRect dst{std::round(x + p.x), std::round(y + p.y), p.w, p.h};
      SDL_RenderTexture(ren_, p.emoji, nullptr, &dst);
    }
  }
  return e.size;
}

void Text::end_frame() {
  frame_++;
  lookups_this_frame_ = 0;
  if (pending_flush_) {  // a fallback font was added: lay text out again with it
    pending_flush_ = false;
    flush_cache();
    return;
  }
  // Evict entries not drawn for ~5 s once the cache grows large.
  if (cache_.size() < 1500 || (frame_ & 63)) return;
  for (auto it = cache_.begin(); it != cache_.end();) {
    if (frame_ - it->second.last_used > 300) {
      destroy(it->second);
      it = cache_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace mpp
