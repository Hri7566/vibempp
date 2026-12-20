#include "audio/synth.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>

namespace mpp {

// ---------------------------------------------------------------------------
// Table generation
// ---------------------------------------------------------------------------

void PianoBank::synth_key(int key, int sr, std::vector<int16_t>& out) {
  const double f0 = 27.5 * std::exp2(key / 12.0);
  const double kf = key / 87.0;  // 0 = lowest, 1 = highest
  // sustain length: ~9 s in the bass down to ~1.1 s at the top
  const double len_s = 9.0 * std::pow(1.1 / 9.0, kf);
  const size_t n = size_t(len_s * sr);
  std::vector<float> buf(n, 0.f);

  const double nyq = std::min(0.45 * sr, 15000.0);
  const double B = 4e-5 * std::exp2(key / 14.0);  // inharmonicity
  const double tau_base = 3.2 * std::pow(0.33 / 3.2, kf);  // prompt decay (s)
  const int max_partials = 48;
  const double strike = 0.12;  // hammer position along the string

  for (int p = 1; p <= max_partials; p++) {
    const double fp = p * f0 * std::sqrt(1 + B * p * p);
    if (fp >= nyq) break;
    double amp = std::pow(double(p), -0.95) * (std::fabs(std::sin(M_PI * p * strike)) + 0.12);
    amp *= 1.0 / (1.0 + std::pow(fp / 4500.0, 2.0));  // soften the very top
    const double tau1 = tau_base / (1 + 0.18 * (p - 1) * (0.6 + kf));
    const double tau2 = tau1 * 4.5;  // aftersound
    // stop rendering this partial once it is inaudible
    const double life = std::min(len_s, tau2 * std::log(amp / 2e-5 + 1));
    const size_t np = std::min(n, size_t(std::max(0.0, life) * sr));
    // a second string slightly detuned produces the characteristic beating
    const int strings = (key > 18 && p <= 10) ? 2 : 1;
    for (int s = 0; s < strings; s++) {
      const double detune = s == 0 ? 1.0 : 1.0 + 0.00035 * (1 + kf);
      const double w = 2 * M_PI * fp * detune / sr;
      const double cw = std::cos(w), sw = std::sin(w);
      double c = 1, si = 0;  // phasor
      const double a = amp / strings;
      double e1 = 0.72 * a, e2 = 0.28 * a;
      const double d1 = std::exp(-1.0 / (tau1 * sr)), d2 = std::exp(-1.0 / (tau2 * sr));
      for (size_t i = 0; i < np; i++) {
        buf[i] += float(si * (e1 + e2));
        const double nc = c * cw - si * sw;
        si = c * sw + si * cw;
        c = nc;
        e1 *= d1;
        e2 *= d2;
        if ((i & 4095) == 4095) {  // renormalize phasor drift
          const double m = 1.0 / std::sqrt(c * c + si * si);
          c *= m;
          si *= m;
        }
      }
    }
  }

  // hammer thump: short lowpassed noise burst, more prominent in the treble
  {
    std::minstd_rand rng(uint32_t(key) * 7919u + 17u);
    std::uniform_real_distribution<float> U(-1.f, 1.f);
    const size_t nn = std::min(n, size_t(0.012 * sr));
    float z = 0;
    const float a = 0.25f + 0.5f * float(kf);
    for (size_t i = 0; i < nn; i++) {
      z += a * (U(rng) - z);
      buf[i] += z * 0.06f * (1 - float(i) / nn);
    }
  }

  // attack ramp (1.5 ms) and tail fade (40 ms) to avoid clicks
  const size_t att = size_t(0.0015 * sr), tail = std::min(n, size_t(0.04 * sr));
  for (size_t i = 0; i < att && i < n; i++) buf[i] *= float(i) / att;
  for (size_t i = 0; i < tail; i++) buf[n - 1 - i] *= float(i) / tail;

  // normalize: equal peak level with a gentle treble tilt
  float peak = 1e-9f;
  for (float v : buf) peak = std::max(peak, std::fabs(v));
  const float target = 0.62f * float(1.0 - 0.25 * kf);
  const float g = target / peak * 32767.f;
  out.resize(n);
  for (size_t i = 0; i < n; i++) out[i] = int16_t(std::lrint(std::clamp(buf[i] * g, -32767.f, 32767.f)));
}

void PianoBank::generate(int sample_rate, unsigned threads) {
  ready_.store(false);
  sr_ = sample_rate;
  auto t0 = std::chrono::steady_clock::now();
  if (!threads) threads = std::max(1u, std::thread::hardware_concurrency());
  std::atomic<int> next{0};
  auto work = [&] {
    // biggest (bass) tables first for better load balance
    for (int i; (i = next.fetch_add(1)) < kNumKeys;) synth_key(i, sr_, tables_[i]);
  };
  std::vector<std::thread> pool;
  for (unsigned t = 1; t < threads; t++) pool.emplace_back(work);
  work();
  for (auto& t : pool) t.join();
  gen_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  ready_.store(true, std::memory_order_release);
}

bool PianoBank::generate_some(int sample_rate, double budget_ms) {
  if (ready()) return true;
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::now();
  if (next_key_ == 0) sr_ = sample_rate, gen_ms_ = 0;
  while (next_key_ < kNumKeys) {
    const int k = next_key_++;
    synth_key(k, sr_, tables_[k]);
    if (std::chrono::duration<double, std::milli>(clk::now() - t0).count() >= budget_ms) break;
  }
  gen_ms_ += std::chrono::duration<double, std::milli>(clk::now() - t0).count();
  if (next_key_ < kNumKeys) return false;
  ready_.store(true, std::memory_order_release);
  return true;
}

size_t PianoBank::bytes() const {
  size_t b = 0;
  for (auto& t : tables_) b += t.size() * sizeof(int16_t);
  return b;
}

// ---------------------------------------------------------------------------
// Voice mixer
// ---------------------------------------------------------------------------

Synth::Synth(int sample_rate, int max_voices) : sr_(sample_rate), max_voices_(max_voices) {
  for (auto& q : queues_) q = std::make_unique<Spsc<SynthEvent>>(1 << 16);
  pending_.reserve(1 << 16);
  due_.reserve(4096);
  voices_.resize(size_t(max_voices) + 64);
  for (int k = 0; k < kNumKeys; k++) {
    const float pan = (k / 87.f - 0.5f) * 0.5f;  // bass left, treble right
    const float ang = (pan + 1) * float(M_PI) / 4;
    pan_l_[k] = std::cos(ang);
    pan_r_[k] = std::sin(ang);
  }
}

bool Synth::post(int source, const SynthEvent& e) {
  if (!queues_[source]->push(e)) {
    stats_.dropped_events.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return true;
}

void Synth::release_voice(Voice& v, float seconds) {
  // exponential fade to -80 dB over `seconds`
  const float mul = std::exp(std::log(1e-4f) / (seconds * sr_));
  if (!v.releasing || mul < v.rel_mul) v.rel_mul = mul;
  v.releasing = true;
  if (v.sampled) v.stage = 5;  // SF2 release starts from the current envelope level
}

Synth::Voice* Synth::alloc_voice() {
  if (active_ >= max_voices_) {
    // over the soft limit: fade out the quietest voice quickly (prefer ones
    // already releasing), and take a slot from the reserve
    Voice* victim = nullptr;
    float best = 1e30f;
    for (auto& v : voices_) {
      if (!v.active || (v.releasing && v.rel_mul < 0.99f && v.gain < 1e-3f)) continue;
      // never the note being started (its other half was just allocated)
      if (cur_group_ && v.group == cur_group_) continue;
      float remain;
      if (!v.sampled) remain = float(v.len - v.pos) / float(v.len);
      else if (v.loop_mode && !v.releasing) remain = 1;
      else remain = float(std::max(0.0, double(v.len) - v.fpos)) / v.start_span;
      // a voice still in its delay/attack has a tiny envelope but is about to be
      // loud: judge it by its gain, or fresh notes always look quietest
      const float level = v.sampled ? v.gain * (v.stage <= 1 ? 1.f : v.env) : v.gain;
      const float score = level * remain * (v.releasing ? 0.1f : 1.f);
      if (score < best) {
        best = score;
        victim = &v;
      }
    }
    // take the whole note: stealing only one half of a stereo pair leaves
    // the other hard-panned (the sound drifts to one side)
    if (victim) {
      const uint32_t g = victim->group;
      for (auto& v : voices_)
        if (v.active && (&v == victim || (g && v.group == g))) release_voice(v, 0.005f);
    }
    stats_.steals.fetch_add(1, std::memory_order_relaxed);
  }
  for (auto& v : voices_)
    if (!v.active) return &v;
  // reserve exhausted: hard steal the oldest
  Voice* slot = &voices_[0];
  for (auto& v : voices_)
    if (v.age < slot->age && !(cur_group_ && v.group == cur_group_)) slot = &v;
  if (const uint32_t g = slot->group)  // its partners go too
    for (auto& v : voices_)
      if (&v != slot && v.active && v.group == g) release_voice(v, 0.005f);
  active_--;
  return slot;
}

void Synth::start_voice(const SynthEvent& e) {
  const Sf2Preset* preset = inst_ ? inst_->preset : nullptr;
  if (!preset && (!bank_ || !bank_->ready())) return;
  // re-striking the same key from the same player damps the previous strike
  for (auto& v : voices_)
    if (v.active && v.key == e.key && v.src == e.src && !v.releasing) release_voice(v, 0.03f);
  if (preset) {
    const int midi = e.key + 21;
    const int vel = std::clamp(int(std::lround(e.vel * 127)), 1, 127);
    const int16_t* samples = inst_->sf->samples().data();
    int started = 0;
    cur_group_ = ++group_counter_ ? group_counter_ : ++group_counter_;
    for (uint16_t zi : preset->by_key[size_t(midi)]) {
      const Sf2Zone& z = preset->zones[zi];
      if (vel < z.vel_lo || vel > z.vel_hi) continue;
      start_sampled(e, z, samples);
      if (++started == 8) break;  // layers/stereo pairs; guard against absurd fonts
    }
    return;
  }
  cur_group_ = 0;
  Voice& v = *alloc_voice();
  const float vel = std::clamp(e.vel, 0.f, 1.f);
  v.sampled = false;
  v.data = bank_->data(e.key);
  v.len = bank_->length(e.key);
  v.pos = 0;
  v.gain = std::pow(vel, 1.4f) * 0.9f + 0.02f;
  v.rel_mul = 1;
  v.releasing = false;
  v.release_s = 0.25f;
  // brightness follows velocity: cutoff 900 Hz .. ~16 kHz
  const float fc = 900.f + 15000.f * vel * vel;
  v.lp_a = 1 - std::exp(-2 * float(M_PI) * fc / sr_);
  v.lp_z = 0;
  v.pan_l = pan_l_[e.key];
  v.pan_r = pan_r_[e.key];
  v.group = 0;
  v.src = e.src;
  v.key = e.key;
  v.age = ++age_counter_;
  v.active = true;
  active_++;
}

void Synth::start_sampled(const SynthEvent& e, const Sf2Zone& z, const int16_t* samples) {
  Voice& v = *alloc_voice();
  const int midi = e.key + 21;
  const float vel = std::clamp(e.vel, 0.f, 1.f);
  const float sr = float(sr_);
  v.sampled = true;
  v.data = samples;
  v.len = z.end;
  v.fpos = z.start;
  v.start_span = float(std::max<uint32_t>(1, z.end - z.start));
  v.loop_mode = z.loop_mode;
  v.loop_start = z.loop_start;
  v.loop_end = z.loop_end;
  const double cents = (midi - z.root_key) * z.scale_tuning + z.cents_offset;
  v.step = std::clamp(std::exp2(cents / 1200.0) * z.sample_rate / sr_, 1e-4, 64.0);
  // linear velocity like the MPP web client (gain node = velocity)
  v.gain = std::pow(10.f, -z.attenuation_db / 20.f) * vel;
  v.rel_mul = 1;
  v.releasing = false;
  v.release_s = std::max(z.release, 0.01f);
  // envelope
  const float key_rel = float(60 - midi);
  const float hold = z.hold * std::exp2(z.hold_key * key_rel / 1200.f);
  const float decay = z.decay * std::exp2(z.decay_key * key_rel / 1200.f);
  v.sus = z.sustain;
  v.att_inc = z.attack > 0 ? 1.f / (z.attack * sr) : 1.f;
  // SF2 decay time = time to fall 100 dB
  v.dec_mul = decay > 0 ? std::exp(std::log(1e-5f) / (decay * sr)) : 0.f;
  v.stage_left = uint32_t(z.delay * sr);
  v.stage = v.stage_left ? 0 : 1;
  v.env = 0;
  v.hold_samples_ = uint32_t(hold * sr);
  const float fc = z.filter_fc_hz;
  v.lp_a = fc >= 0.45f * sr ? 1.f : 1 - std::exp(-2 * float(M_PI) * fc / sr);
  v.lp_z = 0;
  const float ang = (z.pan + 0.5f) * float(M_PI) / 2;
  v.pan_l = std::cos(ang);
  v.pan_r = std::sin(ang);
  v.group = cur_group_;
  v.src = e.src;
  v.key = e.key;
  v.age = ++age_counter_;
  v.active = true;
  active_++;
}

void Synth::mix_sampled(Voice& v, float* o, int frames) {
  const int16_t* d = v.data;
  constexpr float k = 1.f / 32768.f;
  double pos = v.fpos;
  const double step = v.step;
  const bool loop = v.loop_mode == 1 || (v.loop_mode == 3 && !v.releasing);
  const double ls = v.loop_start, le = v.loop_end, span = le - ls;
  const double end = double(v.len) - 1;
  float g = v.gain, env = v.env, z = v.lp_z;
  const float a = v.lp_a, mul = v.rel_mul, pl = v.pan_l, pr = v.pan_r;
  uint8_t stage = v.stage;
  uint32_t left = v.stage_left;
  bool done = false;
  for (int i = 0; i < frames; i++) {
    if (!loop && pos >= end) {
      done = true;
      break;
    }
    switch (stage) {
      case 0:
        if (left == 0 || --left == 0) stage = 1;
        break;
      case 1:
        env += v.att_inc;
        if (env >= 1) {
          env = 1;
          left = v.hold_samples_;
          stage = left ? 2 : 3;
        }
        break;
      case 2:
        if (--left == 0) stage = 3;
        break;
      case 3:
        env *= v.dec_mul;
        if (env <= v.sus) {
          env = v.sus;
          stage = 4;
        }
        break;
      default: break;
    }
    const uint32_t ip = uint32_t(pos);
    const float fr = float(pos - double(ip));
    const float x0 = float(d[ip]) * k, x1 = float(d[ip + 1]) * k;
    z += a * (x0 + fr * (x1 - x0) - z);
    const float s = z * g * env;
    g *= mul;
    o[0] += s * pl;
    o[1] += s * pr;
    o += 2;
    pos += step;
    if (loop && pos >= le) pos -= span * std::floor((pos - ls) / span);
  }
  v.fpos = pos;
  v.gain = g;
  v.env = env;
  v.lp_z = z;
  v.stage = stage;
  v.stage_left = left;
  const float level = g * (stage >= 3 ? std::max(env, v.sus) : 1.f);
  if (done || (v.releasing && g * env < 1e-4f) || (stage >= 3 && level < 1e-5f)) {
    v.active = false;
    active_--;
  }
}

void Synth::apply(const SynthEvent& e) {
  stats_.events.fetch_add(1, std::memory_order_relaxed);
  switch (e.type) {
    case SynthEvent::On:
      if (e.key < kNumKeys) start_voice(e);
      break;
    case SynthEvent::Off:
      for (auto& v : voices_)
        if (v.active && !v.releasing && v.key == e.key && v.src == e.src) release_voice(v, v.release_s);
      break;
    case SynthEvent::AllOff:
      for (auto& v : voices_)
        if (v.active) release_voice(v, 0.1f);
      break;
  }
}

void Synth::mix(float* out, int frames) {
  for (auto& v : voices_) {
    if (!v.active) continue;
    if (v.sampled) {
      mix_sampled(v, out, frames);
      continue;
    }
    const int16_t* d = v.data;
    uint32_t pos = v.pos;
    const int n = int(std::min<uint32_t>(uint32_t(frames), v.len - pos));
    float g = v.gain, z = v.lp_z;
    const float a = v.lp_a, mul = v.rel_mul, pl = v.pan_l, pr = v.pan_r;
    constexpr float k = 1.f / 32768.f;
    float* o = out;
    if (mul == 1.f) {
      for (int i = 0; i < n; i++) {
        z += a * (float(d[pos + i]) * k - z);
        const float s = z * g;
        o[0] += s * pl;
        o[1] += s * pr;
        o += 2;
      }
    } else {
      for (int i = 0; i < n; i++) {
        z += a * (float(d[pos + i]) * k - z);
        const float s = z * g;
        g *= mul;
        o[0] += s * pl;
        o[1] += s * pr;
        o += 2;
      }
    }
    v.pos = pos + uint32_t(n);
    v.gain = g;
    v.lp_z = z;
    if (v.pos >= v.len || (v.releasing && g < 1e-4f)) {
      v.active = false;
      active_--;
    }
  }
}

void Synth::render(float* out, int frames, double block_start_ms) {
  const auto t0 = std::chrono::steady_clock::now();
  if (const Instrument* ni = next_inst_.load(std::memory_order_acquire); ni != inst_) {
    for (auto& v : voices_) v.active = false;  // old voices point into the old font
    active_ = 0;
    inst_ = ni;
    inst_ack_.store(ni, std::memory_order_release);
  }
  std::memset(out, 0, sizeof(float) * 2 * size_t(frames));

  // gather new events
  SynthEvent e;
  for (auto& q : queues_)
    while (q->pop(e)) {
      if (pending_.size() < pending_.capacity()) {
        pending_.push_back({e.t_ms, e});
        std::push_heap(pending_.begin(), pending_.end());
      } else {
        stats_.dropped_events.fetch_add(1, std::memory_order_relaxed);
      }
    }

  // apply events in time order, splitting the block at each event
  const double ms_per_frame = 1000.0 / sr_;
  const double block_end = block_start_ms + frames * ms_per_frame;
  int cursor = 0;
  while (!pending_.empty() && pending_.front().t < block_end) {
    const Pending p = pending_.front();
    std::pop_heap(pending_.begin(), pending_.end());
    pending_.pop_back();
    int off = p.t <= block_start_ms ? 0 : int((p.t - block_start_ms) / ms_per_frame);
    off = std::clamp(off, cursor, frames);
    if (off > cursor) {
      mix(out + 2 * cursor, off - cursor);
      cursor = off;
    }
    apply(p.e);
  }
  if (cursor < frames) mix(out + 2 * cursor, frames - cursor);

  // master volume + peak limiter (fast attack, ~150 ms release)
  const float vol = volume_.load(std::memory_order_relaxed);
  const float rel = std::exp(-1.f / (0.15f * sr_));
  float env = limiter_env_;
  for (int i = 0; i < frames; i++) {
    float l = out[2 * i] * vol, r = out[2 * i + 1] * vol;
    const float pk = std::max(std::fabs(l), std::fabs(r));
    env = pk > env ? pk : env * rel + (1 - rel) * pk;
    const float g = env > 0.95f ? 0.95f / env : 1.f;
    out[2 * i] = std::clamp(l * g, -1.f, 1.f);
    out[2 * i + 1] = std::clamp(r * g, -1.f, 1.f);
  }
  limiter_env_ = env;

  stats_.voices.store(uint32_t(active_), std::memory_order_relaxed);
  if (uint32_t(active_) > stats_.peak_voices.load(std::memory_order_relaxed))
    stats_.peak_voices.store(uint32_t(active_), std::memory_order_relaxed);
  stats_.blocks.fetch_add(1, std::memory_order_relaxed);
  stats_.frames.fetch_add(uint64_t(frames), std::memory_order_relaxed);
  const uint64_t ns = uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  stats_.render_ns_total.fetch_add(ns, std::memory_order_relaxed);
  if (ns > stats_.render_ns_max.load(std::memory_order_relaxed))
    stats_.render_ns_max.store(ns, std::memory_order_relaxed);
}

}  // namespace mpp
