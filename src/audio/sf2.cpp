#include "audio/sf2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <bit>
#include <fstream>
#include <functional>

namespace mpp {
namespace {

// generator operators used here (SF2.04 section 8.1.2)
enum Gen : int {
  kStartOffs = 0, kEndOffs = 1, kStartLoopOffs = 2, kEndLoopOffs = 3, kStartCoarse = 4,
  kFilterFc = 8, kEndCoarse = 12, kPan = 17,
  kDelayVol = 33, kAttackVol = 34, kHoldVol = 35, kDecayVol = 36, kSustainVol = 37, kReleaseVol = 38,
  kKeyToHold = 39, kKeyToDecay = 40, kInstrument = 41, kKeyRange = 43, kVelRange = 44,
  kStartLoopCoarse = 45, kKeynum = 46, kVelocity = 47, kAttenuation = 48, kEndLoopCoarse = 50,
  kCoarseTune = 51, kFineTune = 52, kSampleId = 53, kSampleModes = 54, kScaleTuning = 56,
  kExclusiveClass = 57, kRootKey = 58, kGenCount = 61
};

uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
int16_t s16(const uint8_t* p) { return int16_t(u16(p)); }
uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

struct Chunk {
  const uint8_t* p = nullptr;
  uint32_t n = 0;
};

struct GenSet {
  int v[kGenCount];
  bool set[kGenCount];
};

// Applies the generators of one bag; returns false if the bag is malformed.
void apply_gens(GenSet& g, const Chunk& gens, uint32_t from, uint32_t to) {
  const uint32_t count = gens.n / 4;
  to = std::min(to, count);
  for (uint32_t i = from; i < to; i++) {
    const uint8_t* r = gens.p + i * 4;
    const uint16_t op = u16(r);
    if (op >= kGenCount) continue;
    if (op == kKeyRange || op == kVelRange) g.v[op] = r[2] | (r[3] << 8);  // lo | hi<<8
    else if (op == kInstrument || op == kSampleId) g.v[op] = u16(r + 2);
    else g.v[op] = s16(r + 2);
    g.set[op] = true;
  }
}

bool has_gen(const Chunk& gens, uint32_t from, uint32_t to, uint16_t op) {
  to = std::min(to, gens.n / 4);
  for (uint32_t i = from; i < to; i++)
    if (u16(gens.p + i * 4) == op) return true;
  return false;
}

float tc_to_s(int tc) {
  if (tc <= -12000) return 0;
  return float(std::pow(2.0, std::min(tc, 8000) / 1200.0));
}

bool additive(int op) {
  switch (op) {
    case kStartOffs: case kEndOffs: case kStartLoopOffs: case kEndLoopOffs: case kStartCoarse:
    case kEndCoarse: case kStartLoopCoarse: case kEndLoopCoarse: case kInstrument: case kKeyRange:
    case kVelRange: case kKeynum: case kVelocity: case kSampleId: case kSampleModes:
    case kExclusiveClass: case kRootKey:
      return false;
    default: return true;
  }
}

}  // namespace

bool SoundFont::load(const std::string& path) {
  path_ = path;
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    error_ = "cannot open " + path;
    return false;
  }
  f.seekg(0, std::ios::end);
  const uint64_t size = uint64_t(f.tellg());
  // stream: chunk headers and the (small) preset data are read as needed and
  // the sample data goes straight into samples_, so peak memory ~ file size
  auto rd = [&](uint64_t off, void* dst, size_t n) {
    f.clear();
    f.seekg(std::streamoff(off));
    return bool(f.read(static_cast<char*>(dst), std::streamsize(n)));
  };
  if (!parse_from(rd, size)) return false;
  if (name_.empty()) {
    auto slash = path.find_last_of('/');
    name_ = path.substr(slash == std::string::npos ? 0 : slash + 1);
    if (name_.size() > 4 && name_.ends_with(".sf2")) name_.resize(name_.size() - 4);
  }
  return true;
}

bool SoundFont::parse(const uint8_t* data, size_t size) {
  auto rd = [&](uint64_t off, void* dst, size_t n) {
    if (off > size || n > size - off) return false;
    std::memcpy(dst, data + off, n);
    return true;
  };
  return parse_from(rd, size);
}

size_t SoundFont::bytes() const {
  size_t b = samples_.size() * sizeof(int16_t);
  for (auto& p : presets_) b += p.zones.size() * sizeof(Sf2Zone);
  return b;
}

int SoundFont::find_preset(int bank, int program) const {
  int best = -1;
  for (size_t i = 0; i < presets_.size(); i++) {
    if (presets_[i].bank == bank && presets_[i].program == program) return int(i);
    if (best < 0) best = int(i);  // presets are sorted, so this is the lowest
  }
  return best;
}

bool SoundFont::parse_from(const std::function<bool(uint64_t, void*, size_t)>& rd, uint64_t size) {
  presets_.clear();
  samples_.clear();
  error_.clear();
  name_.clear();
  uint8_t hdr[12];
  if (size < 12 || !rd(0, hdr, 12) || std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "sfbk", 4) != 0) {
    error_ = "not a SoundFont 2 file";
    return false;
  }
  const uint64_t riff_end = std::min<uint64_t>(size, uint64_t(u32(hdr + 4)) + 8);
  struct Loc {
    uint64_t off = 0;
    uint32_t n = 0;
    bool found = false;
  };
  Loc smpl_loc, inam_loc;
  static constexpr const char* kIds[] = {"phdr", "pbag", "pgen", "inst", "ibag", "igen", "shdr"};
  Loc locs[7];
  // walk LIST chunks one level deep, reading only headers
  for (uint64_t off = 12; off + 8 <= riff_end;) {
    uint8_t h[12];
    if (!rd(off, h, 8)) break;
    const uint32_t sz = u32(h + 4);
    if (sz > riff_end - off - 8) break;
    if (std::memcmp(h, "LIST", 4) == 0 && sz >= 4) {
      const uint64_t list = off + 12, list_n = sz - 4;
      for (uint64_t o = 0; o + 8 <= list_n;) {
        uint8_t c[8];
        if (!rd(list + o, c, 8)) break;
        const uint32_t csz = u32(c + 4);
        if (csz > list_n - o - 8) break;
        const Loc loc{list + o + 8, csz, true};
        if (std::memcmp(c, "INAM", 4) == 0) inam_loc = loc;
        else if (std::memcmp(c, "smpl", 4) == 0) smpl_loc = loc;
        for (int i = 0; i < 7; i++)
          if (std::memcmp(c, kIds[i], 4) == 0) locs[i] = loc;
        o += 8 + uint64_t(csz) + (csz & 1);
      }
    }
    off += 8 + uint64_t(sz) + (sz & 1);
  }
  // preset data is small; refuse absurd sizes rather than allocating them
  std::vector<uint8_t> owned[7];
  Chunk ch[7];
  for (int i = 0; i < 7; i++) {
    if (!locs[i].found) continue;
    if (locs[i].n > (64u << 20)) {
      error_ = "SoundFont preset data too large";
      return false;
    }
    owned[i].resize(locs[i].n);
    if (locs[i].n && !rd(locs[i].off, owned[i].data(), locs[i].n)) continue;
    ch[i] = {owned[i].data(), locs[i].n};
  }
  const Chunk &phdr = ch[0], &pbag = ch[1], &pgen = ch[2], &inst = ch[3], &ibag = ch[4], &igen = ch[5], &shdr = ch[6];
  if (inam_loc.found && inam_loc.n) {
    std::string nm(std::min<uint32_t>(inam_loc.n, 256), '\0');
    if (rd(inam_loc.off, nm.data(), nm.size())) name_.assign(nm.c_str());
  }
  // at least one record plus the terminal one in each list (bags need >= 1
  // record so that "bag count - 1" below cannot underflow)
  if (!smpl_loc.found || phdr.n < 76 || pbag.n < 4 || !pgen.p || inst.n < 44 || ibag.n < 4 || !igen.p ||
      shdr.n < 92) {
    error_ = "missing or empty SoundFont chunks";
    return false;
  }
  // samples, padded so linear interpolation may read one past any end
  const uint32_t n_samples = smpl_loc.n / 2;
  samples_.assign(size_t(n_samples) + 64, 0);
  if (!rd(smpl_loc.off, samples_.data(), size_t(n_samples) * 2)) {
    error_ = "truncated sample data";
    samples_.clear();
    return false;
  }
  if constexpr (std::endian::native == std::endian::big)
    for (auto& x : samples_) x = int16_t(std::byteswap(uint16_t(x)));

  const uint32_t n_shdr = shdr.n / 46 - 1;  // last record is the terminal EOS
  const uint32_t n_inst = inst.n / 22 - 1;
  const uint32_t n_phdr = phdr.n / 38 - 1;
  const uint32_t n_ibag = ibag.n / 4, n_pbag = pbag.n / 4;

  GenSet defaults{};
  defaults.v[kFilterFc] = 13500;
  for (int g : {kDelayVol, kAttackVol, kHoldVol, kDecayVol, kReleaseVol}) defaults.v[g] = -12000;
  defaults.v[kKeyRange] = defaults.v[kVelRange] = 127 << 8;
  defaults.v[kKeynum] = defaults.v[kVelocity] = defaults.v[kRootKey] = -1;
  defaults.v[kScaleTuning] = 100;

  auto bag_gen = [](const Chunk& bags, uint32_t b) { return uint32_t(u16(bags.p + 4 * b)); };

  for (uint32_t pi = 0; pi < n_phdr; pi++) {
    const uint8_t* ph = phdr.p + pi * 38;
    Sf2Preset pr;
    pr.name.assign(reinterpret_cast<const char*>(ph), strnlen(reinterpret_cast<const char*>(ph), 20));
    pr.program = u16(ph + 20);
    pr.bank = u16(ph + 22);
    const uint32_t pb0 = u16(ph + 24), pb1 = std::min<uint32_t>(u16(ph + 38 + 24), n_pbag - 1);
    GenSet pglobal{};
    pglobal.v[kKeyRange] = pglobal.v[kVelRange] = 127 << 8;
    for (uint32_t b = pb0; b < pb1; b++) {
      const uint32_t g0 = bag_gen(pbag, b), g1 = bag_gen(pbag, b + 1);
      if (!has_gen(pgen, g0, g1, kInstrument)) {
        if (b == pb0) apply_gens(pglobal, pgen, g0, g1);
        continue;
      }
      GenSet pz = pglobal;
      apply_gens(pz, pgen, g0, g1);
      const uint32_t ii = uint32_t(pz.v[kInstrument]);
      if (ii >= n_inst) continue;
      const uint8_t* ih = inst.p + ii * 22;
      const uint32_t ib0 = u16(ih + 20), ib1 = std::min<uint32_t>(u16(ih + 22 + 20), n_ibag - 1);
      GenSet iglobal = defaults;
      for (uint32_t c = ib0; c < ib1; c++) {
        const uint32_t h0 = bag_gen(ibag, c), h1 = bag_gen(ibag, c + 1);
        if (!has_gen(igen, h0, h1, kSampleId)) {
          if (c == ib0) apply_gens(iglobal, igen, h0, h1);
          continue;
        }
        GenSet v = iglobal;
        apply_gens(v, igen, h0, h1);
        for (int op = 0; op < kGenCount; op++)
          if (additive(op) && pz.set[op]) v.v[op] += pz.v[op];
        // ranges: intersect instrument and preset zones
        const int klo = std::max(v.v[kKeyRange] & 0xff, pz.v[kKeyRange] & 0xff);
        const int khi = std::min((v.v[kKeyRange] >> 8) & 0xff, (pz.v[kKeyRange] >> 8) & 0xff);
        const int vlo = std::max(v.v[kVelRange] & 0xff, pz.v[kVelRange] & 0xff);
        const int vhi = std::min((v.v[kVelRange] >> 8) & 0xff, (pz.v[kVelRange] >> 8) & 0xff);
        if (klo > khi || vlo > vhi || khi > 127 || vhi > 127) continue;
        const uint32_t si = uint32_t(v.v[kSampleId]);
        if (si >= n_shdr) continue;
        const uint8_t* sh = shdr.p + si * 46;
        if (u16(sh + 44) & 0x8000) continue;  // ROM sample
        auto addr = [&](uint32_t base, int fine, int coarse) {
          const int64_t a = int64_t(base) + fine + int64_t(coarse) * 32768;
          return uint32_t(std::clamp<int64_t>(a, 0, n_samples));
        };
        Sf2Zone z;
        z.key_lo = uint8_t(klo);
        z.key_hi = uint8_t(khi);
        z.vel_lo = uint8_t(vlo);
        z.vel_hi = uint8_t(vhi);
        z.start = addr(u32(sh + 20), v.v[kStartOffs], v.v[kStartCoarse]);
        z.end = addr(u32(sh + 24), v.v[kEndOffs], v.v[kEndCoarse]);
        z.loop_start = addr(u32(sh + 28), v.v[kStartLoopOffs], v.v[kStartLoopCoarse]);
        z.loop_end = addr(u32(sh + 32), v.v[kEndLoopOffs], v.v[kEndLoopCoarse]);
        if (z.end <= z.start + 1) continue;
        z.sample_rate = std::clamp<uint32_t>(u32(sh + 36), 400, 384000);
        const int orig = sh[40];
        z.root_key = v.v[kRootKey] >= 0 && v.v[kRootKey] <= 127 ? v.v[kRootKey] : (orig <= 127 ? orig : 60);
        z.cents_offset = float(std::clamp(v.v[kCoarseTune] * 100 + v.v[kFineTune] + int8_t(sh[41]), -12000, 12000));
        z.scale_tuning = float(std::clamp(v.v[kScaleTuning], 0, 1200));
        z.loop_mode = uint8_t(v.v[kSampleModes] & 3);
        if (z.loop_mode == 2) z.loop_mode = 0;
        if (z.loop_mode && (z.loop_start < z.start || z.loop_end > z.end || z.loop_end <= z.loop_start + 1))
          z.loop_mode = 0;
        // EMU hardware (and FluidSynth) scale initialAttenuation by 0.4
        z.attenuation_db = float(std::clamp(v.v[kAttenuation], 0, 1440)) * 0.04f;
        z.pan = float(std::clamp(v.v[kPan], -500, 500)) / 1000.f;
        z.filter_fc_hz = float(8.176 * std::pow(2.0, std::clamp(v.v[kFilterFc], 1500, 13500) / 1200.0));
        z.delay = tc_to_s(v.v[kDelayVol]);
        z.attack = tc_to_s(v.v[kAttackVol]);
        z.hold = tc_to_s(v.v[kHoldVol]);
        z.decay = tc_to_s(v.v[kDecayVol]);
        z.release = tc_to_s(v.v[kReleaseVol]);
        z.sustain = float(std::pow(10.0, -std::clamp(v.v[kSustainVol], 0, 1440) / 200.0));
        z.hold_key = float(std::clamp(v.v[kKeyToHold], -1200, 1200));
        z.decay_key = float(std::clamp(v.v[kKeyToDecay], -1200, 1200));
        if (pr.zones.size() < 65535) pr.zones.push_back(z);
      }
    }
    for (size_t zi = 0; zi < pr.zones.size(); zi++)
      for (int k = pr.zones[zi].key_lo; k <= pr.zones[zi].key_hi; k++) pr.by_key[size_t(k)].push_back(uint16_t(zi));
    if (!pr.zones.empty()) presets_.push_back(std::move(pr));
  }
  std::sort(presets_.begin(), presets_.end(),
            [](const Sf2Preset& a, const Sf2Preset& b) { return a.bank != b.bank ? a.bank < b.bank : a.program < b.program; });
  if (presets_.empty()) {
    error_ = "no playable presets";
    return false;
  }
  return true;
}

}  // namespace mpp
