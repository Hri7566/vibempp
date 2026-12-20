// vibempp — a native C++ client for Multiplayer Piano (multiplayerpiano.net).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
// The browser build takes its options from the page URL: "?url=ws://…&no-login"
// means "--url ws://… --no-login". One argument per line.
EM_JS(char*, vibempp_query_args, (), {
  const out = [];
  for (const [k, v] of new URLSearchParams(location.search)) {
    out.push("--" + k);
    if (v !== "") out.push(v);
  }
  return stringToNewUTF8(out.join("\n"));
});
#endif

#include "app/app.h"

static void usage() {
  std::puts(
      "usage: vibempp [options]\n"
      "  --url URL            server (default wss://backend.multiplayerpiano.net)\n"
      "  --origin ORIGIN      Origin header (default https://multiplayerpiano.net; '' to omit)\n"
      "  --room NAME          room to join (default: last room, else lobby)\n"
      "  --token TOKEN        auth token (else from config; the server may assign one)\n"
      "  --insecure           skip TLS certificate verification (local test servers)\n"
      "  --offline            start in Play Alone mode\n"
      "  --login / --no-login always / never show the token login screen at startup\n"
      "  --no-audio           disable audio output\n"
      "  --sound SF2|builtin  instrument: a SoundFont file or the built-in piano\n"
      "  --site-assets DIR    the site's images (crown, cursor...), default ~/source/repos/frontend/client\n"
      "  --audio-frames N     audio buffer size in frames (default 256)\n"
      "  --voices N           polyphony soft limit (default 384)\n"
      "  --no-vsync           render as fast as possible\n"
      "  --size WxH           initial window size\n"
      "  --font PATH          primary font file\n"
      "  --stats              show the performance overlay (toggle: F3)\n"
      "  --bench SECONDS      run for SECONDS, then print a JSON performance report\n"
      "  --bench-out FILE     write the report to FILE instead of stdout\n"
      "  --synthetic N        offline load test with N fake players\n"
      "  --synthetic-nps R    fake notes per second across all fake players\n"
      "  --no-config          do not read or write the config file\n"
      "  --screenshot FILE    with --bench: save the final frame as BMP\n");
}

#ifdef __EMSCRIPTEN__
constexpr bool kWebBuild = true;
#else
constexpr bool kWebBuild = false;
#endif

int main(int argc, char** argv) {
#ifdef __EMSCRIPTEN__
  // static: the browser's main loop leaves main() without returning, and its
  // stack is reused, so nothing the app keeps pointing at may live there
  static std::vector<std::string> web_args{"vibempp"};
  {
    char* raw = vibempp_query_args();
    std::string q = raw;
    std::free(raw);
    for (size_t i = 0; i < q.size();) {
      size_t nl = q.find('\n', i);
      if (nl == std::string::npos) nl = q.size();
      web_args.push_back(q.substr(i, nl - i));
      i = nl + 1;
    }
  }
  static std::vector<char*> web_argv;
  for (auto& a : web_args) web_argv.push_back(a.data());
  argc = int(web_argv.size());
  argv = web_argv.data();
#endif
  mpp::AppOptions o;
  o.net.room.clear();  // empty: use the remembered room
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      // URL options: "?room=" (no value) is empty, never the next option
      if (kWebBuild && (i + 1 >= argc || std::strncmp(argv[i + 1], "--", 2) == 0)) return {};
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--url") {
      o.net.url = next();
      o.url_given = true;
    }
    else if (a == "--origin") o.net.origin = next();
    else if (a == "--room") o.net.room = next();
    else if (a == "--token") o.net.token = next();
    else if (a == "--insecure") o.net.insecure = true;
    else if (a == "--offline") o.offline = true;
    else if (a == "--login") o.login = 1;
    else if (a == "--no-login") o.login = 0;
    else if (a == "--no-audio") o.audio = false;
    else if (a == "--sound") o.sound = next();
    else if (a == "--site-assets") o.site_assets = next();
    else if (a == "--audio-frames") o.audio_frames = std::atoi(next().c_str());
    else if (a == "--voices") o.max_voices = std::atoi(next().c_str());
    else if (a == "--no-vsync") o.vsync = false;
    else if (a == "--size") std::sscanf(next().c_str(), "%dx%d", &o.width, &o.height);
    else if (a == "--font") o.font = next();
    else if (a == "--stats") o.stats = true;
    else if (a == "--bench") o.bench_seconds = std::atof(next().c_str());
    else if (a == "--bench-out") o.bench_out = next();
    else if (a == "--synthetic") o.synthetic_ppl = std::atoi(next().c_str());
    else if (a == "--synthetic-nps") o.synthetic_nps = std::atof(next().c_str());
    else if (a == "--no-config") o.persist = false;
    else if (a == "--screenshot") o.screenshot = next();
    else if (a == "--open") o.open_panel = next();
    else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else if (kWebBuild) {
      std::fprintf(stderr, "vibempp: ignoring unknown URL option %s\n", a.c_str());  // a stray ?param
    } else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      usage();
      return 2;
    }
  }
#ifdef __EMSCRIPTEN__
  static mpp::App app;  // see web_args: must outlive main()'s stack frame
#else
  mpp::App app;
#endif
  return app.run(std::move(o));
}
