#pragma once
// Piano synthesis.
//  * PianoBank precomputes one int16 table per key at the output sample rate
//    using additive synthesis (inharmonic partials, two-stage decay, string
//    detuning and a hammer transient). Generated in parallel at startup.
//  * Synth mixes table voices. Rendering is allocation-free and lock-free:
//    events arrive through SPSC queues and are applied sample-accurately.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "audio/sf2.h"
#include "proto/notes.h"
#include "util/spsc.h"

namespace mpp {

class PianoBank {
 public:
  // Blocking; uses `threads` workers (0 = hardware concurrency).
  void generate(int sample_rate, unsigned threads = 0);
  // Non-blocking alternative: generates keys for about budget_ms, true once all
  // are done (the browser build, which has no threads, calls it once a frame).
  bool generate_some(int sample_rate, double budget_ms);
  bool ready() const { return ready_.load(std::memory_order_acquire); }
  int sample_rate() const { return sr_; }
  const int16_t* data(int key) const { return tables_[key].data(); }
  uint32_t length(int key) const { return uint32_t(tables_[key].size()); }
  size_t bytes() const;
  double generate_ms() const { return gen_ms_; }

  static void synth_key(int key, int sample_rate, std::vector<int16_t>& out);

 private:
  int sr_ = 48000;
  std::vector<int16_t> tables_[kNumKeys];
  std::atomic<bool> ready_{false};
  double gen_ms_ = 0;
  int next_key_ = 0;  // generate_some progress
};

// What the synth plays: a SoundFont preset, or the built-in PianoBank when
// preset is null. Immutable once handed to the synth.
struct Instrument {
  std::shared_ptr<const SoundFont> sf;
  const Sf2Preset* preset = nullptr;
  std::string name;
};

struct SynthEvent {
  enum Type : uint8_t { On, Off, AllOff };
  double t_ms;  // Clock::ms() domain; <= now means "immediately"
  uint32_t src;  // who played it (participant hash); same src+key retriggers
  uint8_t key;
  Type type;
  float vel;
};

struct SynthStats {
  std::atomic<uint32_t> voices{0}, peak_voices{0};
  std::atomic<uint64_t> events{0}, dropped_events{0}, steals{0};
  std::atomic<uint64_t> blocks{0}, frames{0};
  std::atomic<uint64_t> render_ns_total{0}, render_ns_max{0};
};

class Synth {
 public:
  static constexpr int kSources = 2;  // independent producer queues
  explicit Synth(int sample_rate, int max_voices = 384);

  void set_bank(const PianoBank* b) { bank_ = b; }
  // Any thread. Takes effect at the next audio block; sounding voices stop.
  // The caller keeps `i` alive until instrument_ack() == i (the audio thread
  // has switched to it); nullptr selects the built-in piano.
  void set_instrument(const Instrument* i) { next_inst_.store(i, std::memory_order_release); }
  const Instrument* instrument_ack() const { return inst_ack_.load(std::memory_order_acquire); }
  // Producer side (thread-safe per source index: one producer thread each).
  bool post(int source, const SynthEvent& e);
  void set_volume(float v) { volume_.store(v, std::memory_order_relaxed); }
  float volume() const { return volume_.load(std::memory_order_relaxed); }

  // Audio thread: render `frames` interleaved stereo float samples. The block
  // is assumed to start sounding at `block_start_ms`.
  void render(float* out, int frames, double block_start_ms);

  const SynthStats& stats() const { return stats_; }
  int sample_rate() const { return sr_; }
  int max_voices() const { return max_voices_; }

 private:
  struct Voice {
    const int16_t* data = nullptr;
    uint32_t len = 0, pos = 0;
    // sampled (SoundFont) voices: resampled with linear interpolation
    bool sampled = false;
    uint8_t loop_mode = 0;  // 0 none, 1 continuous, 3 until release
    uint8_t stage = 0;      // envelope: 0 delay 1 attack 2 hold 3 decay 4 sustain 5 frozen (released)
    double fpos = 0, step = 1;
    uint32_t loop_start = 0, loop_end = 0;  // len doubles as the end address
    uint32_t stage_left = 0, hold_samples_ = 0;
    float env = 1, att_inc = 1, dec_mul = 1, sus = 1, release_s = 0.25f, start_span = 1;
    float gain = 0;      // current amplitude
    float rel_mul = 1;   // per-sample multiplier once releasing (1 = held)
    float lp_a = 1, lp_z = 0;  // one-pole lowpass (velocity brightness)
    float pan_l = 0.7f, pan_r = 0.7f;
    uint32_t group = 0;  // voices from one note-on (SF2 stereo pairs, layers) live and die together
    uint32_t src = 0;
    uint32_t age = 0;
    uint8_t key = 0;
    bool active = false;
    bool releasing = false;
  };
  struct Pending {
    double t;
    SynthEvent e;
    bool operator<(const Pending& o) const { return t > o.t; }  // min-heap
  };

  void apply(const SynthEvent& e);
  void start_voice(const SynthEvent& e);
  void start_sampled(const SynthEvent& e, const Sf2Zone& z, const int16_t* samples);
  Voice* alloc_voice();
  void mix_sampled(Voice& v, float* out, int frames);
  void release_voice(Voice& v, float seconds);
  void mix(float* out, int frames);

  const int sr_;
  const int max_voices_;
  const PianoBank* bank_ = nullptr;
  std::atomic<const Instrument*> next_inst_{nullptr}, inst_ack_{nullptr};
  const Instrument* inst_ = nullptr;
  std::unique_ptr<Spsc<SynthEvent>> queues_[kSources];
  std::vector<Pending> pending_;  // heap, capacity reserved up front
  std::vector<Voice> voices_;     // max_voices_ + reserve for fading steals
  std::vector<SynthEvent> due_;
  int active_ = 0;
  uint32_t age_counter_ = 0;
  uint32_t group_counter_ = 0, cur_group_ = 0;
  std::atomic<float> volume_{0.8f};
  float limiter_env_ = 1;
  float pan_l_[kNumKeys], pan_r_[kNumKeys];
  SynthStats stats_;
};

}  // namespace mpp
