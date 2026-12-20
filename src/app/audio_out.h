#pragma once
// SDL3 audio output driving the Synth from the device callback, plus the
// choice of instrument (built-in piano or a SoundFont preset).
#include <SDL3/SDL.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio/sf2.h"
#include "audio/synth.h"

namespace mpp {

class AudioOut {
 public:
  ~AudioOut();
  // Returns false if no audio device could be opened (the app keeps running).
  bool open(int sample_rate, int buffer_frames, int max_voices);
  void close();
  Synth* synth() { return synth_.get(); }
  PianoBank& bank() { return bank_; }
  bool is_open() const { return stream_ != nullptr; }
  int sample_rate() const { return sr_; }
  int buffer_frames() const { return frames_; }
  // DSP load = time spent rendering / real time elapsed (0..1+).
  double dsp_load() const;

  // ---- instrument selection (UI thread)
  void select_builtin();
  // Loads in the background if the file isn't the current one.
  void select_sf2(const std::string& path, int bank = 0, int program = 0);
  void update();  // call every frame: finishes loads, frees retired instruments
  bool loading() const { return loading_; }
  const std::string& sound_name() const { return name_; }
  const std::string& sound_path() const { return path_; }  // empty = built-in
  int sound_bank() const { return bank_no_; }
  int sound_program() const { return program_; }
  const SoundFont* font() const { return font_.get(); }  // current file, if any
  // Last load error; cleared by the next successful selection.
  const std::string& error() const { return error_; }
  double load_ms() const { return load_ms_; }

  // .sf2 files in the usual places (XDG data dirs, ~/Documents, /usr/share/soundfonts).
  static std::vector<std::string> find_soundfonts();

 private:
  static void SDLCALL callback(void* user, SDL_AudioStream* s, int additional, int total);
  void ensure_bank();
  void install(std::shared_ptr<const SoundFont> sf, int bank, int program);
  void start_load(const std::string& path, int bank, int program);

  SDL_AudioStream* stream_ = nullptr;
  std::unique_ptr<Synth> synth_;
  PianoBank bank_;
  bool bank_started_ = false;
  std::vector<float> buf_;
  int sr_ = 48000, frames_ = 256;

  std::shared_ptr<const SoundFont> font_;
  std::shared_ptr<Instrument> cur_;
  std::vector<std::shared_ptr<Instrument>> retired_;
  std::string name_ = "Built-in piano", path_, error_;
  int bank_no_ = 0, program_ = 0;
  double load_ms_ = 0;

  struct Request {
    std::string path;
    int bank = 0, program = 0;
  };
  std::thread loader_;
  std::atomic<bool> load_done_{false};
  bool loading_ = false;
  Request loading_req_;
  std::unique_ptr<Request> queued_;
  std::shared_ptr<SoundFont> loaded_;
  double load_t0_ = 0;
};

}  // namespace mpp
