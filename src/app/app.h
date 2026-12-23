#pragma once
#include <SDL3/SDL.h>

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "app/audio_out.h"
#include "app/midi_in.h"
#include "app/text.h"
#include "core/client.h"
#include "util/config.h"

namespace mpp {

struct AppOptions {
  MppClient::Options net;
  bool offline = false;
  bool vsync = true;
  bool audio = true;
#ifdef __EMSCRIPTEN__
  int audio_frames = 1024;  // the browser runs audio on the main thread: more slack
#else
  int audio_frames = 256;
#endif
  int max_voices = 384;
  int width = 1280, height = 720;
  std::string font;
  bool stats = false;
  double bench_seconds = 0;  // >0: run, print a JSON report, exit
  std::string bench_out;     // report file (default stdout)
  int synthetic_ppl = 0;     // local fake load (no server needed)
  double synthetic_nps = 0;  // fake notes per second (total)
  bool persist = true;       // load/save ~/.config/vibempp/config
  std::string screenshot;    // with bench: save a BMP of the last frame
  std::string open_panel;    // testing: rooms|settings|newroom|roomsettings|menu once connected
  int login = -1;            // token login screen at startup: -1 auto (unless --token/--offline), 0 no, 1 yes
  bool url_given = false;
  std::string sound;         // "builtin" or a .sf2 path (else the saved choice / MPPClassic.sf2)
  std::string site_assets;   // folder with the site's images (client/ of mppnet/frontend)
};

class App : public MppClient::Listener {
 public:
  App();
  ~App() override;
  int run(AppOptions opt);

  // MppClient::Listener
  void on_note(const Participant* p, int key, float vel, bool stop, double when_ms, bool remote) override;
  void on_chat(const ChatLine& line) override;
  void on_notification(const MsgNotification& n) override;
  void on_token(const std::string& token) override;
  void on_custom(const std::string& from, const std::string& data_json) override;
  void on_channel() override;
  void on_participant_left(const Participant& p) override;
  void on_participant_joined(const Participant& p) override;
  void on_participant_changed(const Participant& p, const std::string& old_name, const std::string& old_color) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

}  // namespace mpp
