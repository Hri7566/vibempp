#pragma once
// Cached text rendering over SDL3_ttf's renderer text engine. Laid-out
// TTF_Text objects are cached by (font, wrap width, string) and evicted when
// unused, so steady-state frames do no shaping or glyph rasterization.
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "util/color.h"

namespace mpp {

enum class Font : uint8_t { Small, Normal, Bold, Large, Italic, BoldItalic, Mono, Huge, Count };  // Huge: bold, the site's big player count

class Text {
 public:
  bool init(SDL_Renderer* r, const std::string& font_override, float scale);
  void shutdown();
  void set_scale(float scale);  // HiDPI
  bool ready() const { return fonts_[0] != nullptr; }  // init() succeeded
  // A font file that appeared after init (the browser build downloads the big
  // CJK and emoji fonts in the background): becomes a fallback, or the emoji font.
  void add_font_file(const std::string& path);

  struct Size {
    float w = 0, h = 0;
  };
  Size measure(Font f, std::string_view s, int wrap = 0);
  // Draws at top-left (x, y); returns its size.
  // shadow=true: a drop-shadow pass (emoji are skipped so they stay crisp)
  Size draw(Font f, std::string_view s, float x, float y, Rgba color, int wrap = 0, bool shadow = false);
  float line_height(Font f) const { return line_h_[int(f)]; }
  // The font's size in pixels (at the current scale).
  float px_size(Font f) const;
  // A string rendered once in white (for scaling, rotating, tinting); the
  // caller owns the texture. Null on failure.
  SDL_Texture* render_texture(Font f, std::string_view s, int* w, int* h);

  // Rich text: runs of different fonts laid out together with word wrap.
  // Pieces carry the index of the span they came from, so the caller decides
  // colors, backgrounds and decorations (and can hit-test pieces).
  struct Piece {
    TTF_Text* text = nullptr;  // or
    SDL_Texture* emoji = nullptr;
    float x = 0, y = 0, w = 0, h = 0;
    int span = -1;
  };
  struct RichSpan {
    std::string_view text;
    Font font = Font::Normal;
    float pad = 0;  // empty space kept before and after the span (px), e.g. around a mention pill
  };
  // Cached like plain text. The returned reference is valid until end_frame().
  const std::vector<Piece>& rich(const std::vector<RichSpan>& spans, int wrap, Size* size = nullptr);
  void draw_piece(const Piece& p, float x, float y, Rgba color, bool shadow = false);
  // Like the site's `text-shadow: #444 1px 1px`, every draw gets a 1 px shadow
  // first (a faint light one under dark text). Callers that draw their own
  // shadow pass, or sit on white fields, turn it off around their drawing.
  bool auto_shadow = true;
  // The shadow's color and strength (Settings → Appearance → Text shadow): 0 = none.
  Rgba shadow_rgb{0x44, 0x44, 0x44, 255};
  float shadow_k = 1;
  struct NoShadow {
    Text& t;
    bool was;
    explicit NoShadow(Text& tx) : t(tx), was(tx.auto_shadow) { t.auto_shadow = false; }
    ~NoShadow() { t.auto_shadow = was; }
  };
  void end_frame();  // eviction

  size_t cache_size() const { return cache_.size(); }
  uint64_t misses() const { return misses_; }
  uint64_t hits() const { return hits_; }

 private:
  // Strings containing color emoji are laid out as pieces: SDL_ttf cannot
  // scale the bitmap-only emoji font, so emoji are drawn from scaled
  // per-codepoint textures and the rest through TTF_Text runs.
  struct Entry {
    TTF_Text* text = nullptr;
    std::vector<Piece> pieces;
    Size size;
    uint64_t last_used = 0;
  };
  struct KeyHash {
    size_t operator()(const std::string& k) const { return std::hash<std::string>()(k); }
  };
  Entry& get(Font f, std::string_view s, int wrap);
  bool is_emoji_only(uint32_t cp);
  SDL_Texture* emoji_texture(uint32_t cp);
  void layout_composite(Font f, std::string_view s, int wrap, Entry& e);
  void layout_rich(const std::vector<RichSpan>& spans, int wrap, Entry& e);
  void destroy(Entry& e);
  void open_fonts();
  void close_fonts();
  void flush_cache();

  SDL_Renderer* ren_ = nullptr;
  TTF_TextEngine* engine_ = nullptr;
  std::string primary_regular_, primary_bold_, italic_, bold_italic_, mono_;
  struct FallbackFace {
    std::string path;
    long index = 0;  // face in a .ttc collection
  };
  std::vector<FallbackFace> fallback_paths_;
  // fontconfig fallback: characters already looked up, and a cache refresh
  // queued for the next frame after a font was added
  std::unordered_map<uint32_t, bool> cp_checked_;
  bool pending_flush_ = false;
  int lookups_this_frame_ = 0;
  void ensure_coverage(std::string_view s);
  bool covered(uint32_t cp) const;
  bool add_fallback_for(uint32_t cp);
  TTF_Font* open_face(const FallbackFace& f, float pt) const;
  std::vector<TTF_Font*> owned_;  // all opened fonts incl. fallbacks
  std::string emoji_path_;
  TTF_Font* emoji_font_ = nullptr;
  std::unordered_map<uint32_t, bool> emoji_class_;
  std::unordered_map<uint32_t, SDL_Texture*> emoji_tex_;
  TTF_Font* fonts_[int(Font::Count)] = {};
  float line_h_[int(Font::Count)] = {};
  float scale_ = 1;
  std::unordered_map<std::string, Entry, KeyHash> cache_;
  std::string key_;  // scratch
  uint64_t frame_ = 0, hits_ = 0, misses_ = 0;
};

}  // namespace mpp
