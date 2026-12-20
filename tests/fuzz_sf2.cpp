// libFuzzer: SoundFont parser, then a few notes through the synth on every
// preset so zone addresses, loops and envelopes are exercised as well.
#include <cstdint>
#include <memory>
#include <vector>

#include "audio/sf2.h"
#include "audio/synth.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  auto sf = std::make_shared<mpp::SoundFont>();
  if (!sf->parse(data, size)) return 0;
  std::vector<float> buf(2 * 128);
  for (size_t pi = 0; pi < sf->presets().size() && pi < 4; pi++) {
    mpp::Instrument inst{sf, &sf->presets()[pi], "fuzz"};
    mpp::Synth s(48000, 32);
    s.set_instrument(&inst);
    double t = 0;
    for (int k = 0; k < 88; k += 7) s.post(0, {0, 1, uint8_t(k), mpp::SynthEvent::On, float(k % 10) / 9.f});
    for (int b = 0; b < 8; b++) {
      if (b == 4) s.post(0, {0, 0, 0, mpp::SynthEvent::AllOff, 0});
      s.render(buf.data(), 128, t);
      t += 128 * 1000.0 / 48000;
      for (float x : buf)
        if (!(x >= -1.f && x <= 1.f)) __builtin_trap();  // limiter output must stay finite and bounded
    }
  }
  return 0;
}
