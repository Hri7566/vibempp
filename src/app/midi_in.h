#pragma once
// MIDI in/out (RtMidi/ALSA; Web MIDI in the browser build), like the site's
// "MIDI In/Out" connections.
// Inputs: enabled ports feed note events straight to the synth (lowest
// latency) and to a queue the UI thread drains for network/visuals.
// Outputs: enabled ports receive every note heard in the room.
// Ports are matched by name across rescans so hot-plugged devices keep their
// on/off state; the UI thread owns all port management.
#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "audio/synth.h"
#include "util/spsc.h"

namespace mpp {

struct MidiNote {
  int key;  // 0..87, or -1 for sustain pedal
  float vel;
  bool on;
  bool sounded;  // note-on already sent straight to the synth
};

struct MidiPort {
  std::string name;
  bool enabled = false;
};

class MidiIn {
 public:
  MidiIn();
  ~MidiIn();
  // Starts MIDI: inputs are on unless named in `inputs_off`, outputs are off
  // unless named in `outputs_on` (the site's defaults). Returns ports found.
  int open_all(Synth* synth, uint32_t src_id, std::set<std::string> inputs_off = {},
               std::set<std::string> outputs_on = {});
  void close_all();
  // Rescans the system's ports (hot-plug); true if the list changed.
  bool refresh();
  bool poll(MidiNote& out) { return queue_.pop(out); }
  bool available() const;
  // Empty when fine; else why there are no ports yet (the browser build:
  // waiting for permission, blocked, or no Web MIDI in this browser).
  std::string status() const;

  const std::vector<MidiPort>& inputs() const { return inputs_; }
  const std::vector<MidiPort>& outputs() const { return outputs_; }
  void set_input_enabled(size_t i, bool on);
  void set_output_enabled(size_t i, bool on);
  // Names of disabled inputs / enabled outputs, to save.
  std::set<std::string> inputs_off() const;
  std::set<std::string> outputs_on() const;

  // Sends a note to every enabled output (key 0..87; vel 0..1).
  void send_note(int key, float vel, bool on);
  void all_notes_off();
  bool has_outputs() const;  // any output enabled and open

  // UI thread sets whether note-ons may bypass it (quota/crownsolo allow it).
  void set_direct_allowed(bool on) { direct_.store(on, std::memory_order_relaxed); }
  // Like the site's "Disable MIDI Drum Channel": ignore notes on channel 10.
  void set_ignore_drums(bool on) { ignore_drums_.store(on, std::memory_order_relaxed); }
  bool ignore_drums() const { return ignore_drums_.load(std::memory_order_relaxed); }

  // kept for callers that only list inputs
  std::vector<std::string> port_names() const {
    std::vector<std::string> v;
    for (auto& p : inputs_) v.push_back(p.name);
    return v;
  }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  Spsc<MidiNote> queue_{4096};
  std::atomic<bool> direct_{true};
  std::atomic<bool> ignore_drums_{true};
  std::vector<MidiPort> inputs_, outputs_;
  std::set<std::string> want_in_off_, want_out_on_;
  void handle(const std::vector<unsigned char>& msg);
#ifdef __EMSCRIPTEN__
 public:
  void handle_web(int status, int d1, int d2) { handle({uint8_t(status), uint8_t(d1), uint8_t(d2)}); }
#endif
};

}  // namespace mpp
