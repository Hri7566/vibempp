#pragma once
// SoundFont 2 loader. Parses the RIFF structure, resolves preset -> instrument
// -> sample zones (global zones, preset generators added to instrument ones,
// key/velocity ranges intersected) and flattens them into Zones that the
// synth can start without further lookups.
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mpp {

struct Sf2Zone {
  uint8_t key_lo = 0, key_hi = 127, vel_lo = 0, vel_hi = 127;
  // sample addresses: absolute indices into SoundFont::samples()
  uint32_t start = 0, end = 0, loop_start = 0, loop_end = 0;
  uint8_t loop_mode = 0;  // 0 none, 1 continuous, 3 loop until release
  int root_key = 60;      // after overridingRootKey
  float cents_offset = 0;  // coarse*100 + fine + sample pitch correction
  float scale_tuning = 100;
  uint32_t sample_rate = 44100;
  float attenuation_db = 0;  // initialAttenuation (EMU 0.4 scaling applied)
  float pan = 0;             // -0.5 .. 0.5
  float filter_fc_hz = 20000;
  // volume envelope, seconds / linear level
  float delay = 0, attack = 0, hold = 0, decay = 0, release = 0;
  float sustain = 1;  // linear amplitude
  float hold_key = 0, decay_key = 0;  // keynumToVolEnvHold/Decay (timecents per key)
};

struct Sf2Preset {
  std::string name;
  int bank = 0, program = 0;
  std::vector<Sf2Zone> zones;
  std::array<std::vector<uint16_t>, 128> by_key;  // zone indices covering each MIDI key
};

class SoundFont {
 public:
  // Returns false and sets error() on failure. Reads the whole file.
  bool load(const std::string& path);
  bool parse(const uint8_t* data, size_t size);  // for tests / fuzzing

  const std::string& error() const { return error_; }
  const std::string& name() const { return name_; }
  const std::string& path() const { return path_; }
  const std::vector<Sf2Preset>& presets() const { return presets_; }
  const std::vector<int16_t>& samples() const { return samples_; }
  size_t bytes() const;

  // Index of the preset (bank, program), else the lowest-numbered one; -1 if none.
  int find_preset(int bank, int program) const;

 private:
  // rd(offset, dst, n) reads n bytes of the file; false if out of range
  bool parse_from(const std::function<bool(uint64_t, void*, size_t)>& rd, uint64_t size);
  std::string error_, name_, path_;
  std::vector<int16_t> samples_;
  std::vector<Sf2Preset> presets_;
};

}  // namespace mpp
