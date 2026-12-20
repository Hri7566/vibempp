#include "app/audio_out.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include "util/clock.h"

namespace mpp {

AudioOut::~AudioOut() {
  close();
  if (loader_.joinable()) loader_.join();
}

bool AudioOut::open(int sample_rate, int buffer_frames, int max_voices) {
  sr_ = sample_rate;
  frames_ = buffer_frames;
  synth_ = std::make_unique<Synth>(sr_, max_voices);
  synth_->set_bank(&bank_);
  buf_.resize(size_t(2 * 8192));

  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(buffer_frames).c_str());
  SDL_AudioSpec spec{SDL_AUDIO_F32, 2, sr_};
  stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &AudioOut::callback, this);
  if (!stream_) {
    SDL_Log("vibempp: audio disabled: %s", SDL_GetError());
    return false;
  }
  SDL_ResumeAudioStreamDevice(stream_);
  return true;
}

void AudioOut::close() {
  if (stream_) SDL_DestroyAudioStream(stream_);
  stream_ = nullptr;
}

void AudioOut::ensure_bank() {
  if (bank_started_) return;
  bank_started_ = true;
  // Generate tables in the background; piano voices start once ready().
#ifdef __EMSCRIPTEN__
  // no threads in the browser: update() generates a few keys each frame
#else
  std::thread([this] { bank_.generate(sr_); }).detach();
#endif
}

void AudioOut::select_builtin() {
  if (!synth_) return;
  ensure_bank();
  queued_.reset();
  retired_.push_back(std::move(cur_));
  cur_ = std::make_shared<Instrument>();
  cur_->name = "Built-in piano";
  synth_->set_instrument(cur_.get());
  font_.reset();
  name_ = cur_->name;
  path_.clear();
  error_.clear();
}

void AudioOut::install(std::shared_ptr<const SoundFont> sf, int bank, int program) {
  const int idx = sf->find_preset(bank, program);
  if (idx < 0) return;
  const Sf2Preset& p = sf->presets()[size_t(idx)];
  auto inst = std::make_shared<Instrument>();
  inst->sf = sf;
  inst->preset = &p;
  inst->name = sf->presets().size() > 1 ? sf->name() + " · " + p.name : sf->name();
  retired_.push_back(std::move(cur_));
  cur_ = std::move(inst);
  synth_->set_instrument(cur_.get());
  font_ = std::move(sf);
  name_ = cur_->name;
  path_ = font_->path();
  bank_no_ = p.bank;
  program_ = p.program;
  error_.clear();
}

void AudioOut::start_load(const std::string& path, int bank, int program) {
  loading_ = true;
  loading_req_ = {path, bank, program};
  load_done_.store(false);
  load_t0_ = Clock::ms();
  loaded_ = std::make_shared<SoundFont>();
#ifdef __EMSCRIPTEN__
  loaded_->load(path);  // from the page's preloaded files: fast, and there are no threads
  load_done_.store(true, std::memory_order_release);
#else
  loader_ = std::thread([this, path, sf = loaded_] {
    sf->load(path);
    load_done_.store(true, std::memory_order_release);
  });
#endif
}

void AudioOut::select_sf2(const std::string& path, int bank, int program) {
  if (!synth_) return;
  if (font_ && font_->path() == path) {
    install(font_, bank, program);
    return;
  }
  if (loading_) {
    queued_ = std::make_unique<Request>(Request{path, bank, program});
    return;
  }
  start_load(path, bank, program);
}

void AudioOut::update() {
#ifdef __EMSCRIPTEN__
  if (bank_started_ && !bank_.ready()) bank_.generate_some(sr_, 6);
#endif
  if (loading_ && load_done_.load(std::memory_order_acquire)) {
    if (loader_.joinable()) loader_.join();
    loading_ = false;
    load_ms_ = Clock::ms() - load_t0_;
    if (loaded_->error().empty()) {
      install(std::move(loaded_), loading_req_.bank, loading_req_.program);
    } else {
      error_ = loaded_->error();
      SDL_Log("vibempp: soundfont: %s", error_.c_str());
      if (!cur_) select_builtin();  // nothing playable yet: fall back
      error_ = loaded_->error();
    }
    loaded_.reset();
    if (queued_) {
      Request r = *queued_;
      queued_.reset();
      select_sf2(r.path, r.bank, r.program);
    }
  }
  // the audio thread has switched to cur_: nothing it could touch is retired
  if (!retired_.empty() && synth_ && synth_->instrument_ack() == cur_.get()) retired_.clear();
}

std::vector<std::string> AudioOut::find_soundfonts() {
  namespace fs = std::filesystem;
  std::vector<fs::path> dirs;
  const char* home = std::getenv("HOME");
  const char* xdg = std::getenv("XDG_DATA_HOME");
  fs::path data = xdg && *xdg ? fs::path(xdg) : home ? fs::path(home) / ".local/share" : fs::path();
  if (!data.empty()) {
    dirs.push_back(data / "vibempp/soundfonts");
    dirs.push_back(data / "soundfonts");
  }
  if (home) {
    dirs.push_back(fs::path(home) / "Documents");
    dirs.push_back(fs::path(home) / "Music");
  }
#ifdef __EMSCRIPTEN__
  dirs.push_back("/user/soundfonts");  // dropped on the page (IndexedDB)
  dirs.push_back("/soundfonts");       // bundled with the page
#endif
  dirs.push_back("/usr/share/soundfonts");
  dirs.push_back("/usr/share/sounds/sf2");
  dirs.push_back("/usr/local/share/soundfonts");
  std::vector<std::string> out;
  for (auto& d : dirs) {
    std::error_code ec;
    for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code ec2;
      if (!it->is_regular_file(ec2)) continue;
      std::string ext = it->path().extension().string();
      std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
      if (ext != ".sf2") continue;
      std::string p = fs::weakly_canonical(it->path(), ec2).string();
      if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    }
  }
  return out;
}

void SDLCALL AudioOut::callback(void* user, SDL_AudioStream* s, int additional, int) {
  auto* self = static_cast<AudioOut*>(user);
  int frames = additional / int(2 * sizeof(float));
  const double now = Clock::ms();
  double t = now;
  while (frames > 0) {
    const int n = std::min(frames, int(self->buf_.size() / 2));
    self->synth_->render(self->buf_.data(), n, t);
    SDL_PutAudioStreamData(s, self->buf_.data(), n * int(2 * sizeof(float)));
    t += n * 1000.0 / self->sr_;
    frames -= n;
  }
}

double AudioOut::dsp_load() const {
  if (!synth_) return 0;
  const auto& st = synth_->stats();
  const double audio_ns = double(st.frames.load()) * 1e9 / sr_;
  return audio_ns > 0 ? double(st.render_ns_total.load()) / audio_ns : 0;
}

}  // namespace mpp
