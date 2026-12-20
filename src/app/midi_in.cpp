#include "app/midi_in.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <cmath>
#include <map>


#ifdef VIBEMPP_HAVE_RTMIDI
#include <rtmidi/RtMidi.h>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace mpp {

#ifdef __EMSCRIPTEN__
// ---- Web MIDI (the browser build) -------------------------------------------
// The page keeps the MIDIAccess and the open ports; ports are named by their
// .name (with a " #2" suffix for duplicates). Messages arrive on the main thread.
namespace {
MidiIn* g_web_midi = nullptr;
}
extern "C" EMSCRIPTEN_KEEPALIVE void vibempp_midi_msg(int status, int d1, int d2) {
  if (g_web_midi) g_web_midi->handle_web(status, d1, d2);
}
EM_JS(void, web_midi_request, (), {
  const vm = Module.vibeMidi = Module.vibeMidi || { state: "idle", openIn: new Map(), openOut: new Map() };
  if (vm.state !== "idle") return;
  if (!navigator.requestMIDIAccess) { vm.state = "unsupported"; return; }
  vm.state = "pending";
  navigator.requestMIDIAccess({ sysex: false }).then(
    (access) => { vm.access = access; vm.state = "ok"; },
    (err) => { vm.state = "denied"; console.warn("vibempp: MIDI access:", err); });
});
// 0 ok, 1 waiting for permission, 2 blocked, 3 no Web MIDI
EM_JS(int, web_midi_state, (), {
  const s = Module.vibeMidi ? Module.vibeMidi.state : "idle";
  return { ok: 0, idle: 1, pending: 1, denied: 2, unsupported: 3 }[s];
});
// the ports, by name: {name: port}; duplicates get " #2", " #3"...
EM_JS(char*, web_midi_list, (int outputs), {
  const vm = Module.vibeMidi;
  if (!vm || !vm.access) return stringToNewUTF8("");
  const names = [], seen = {};
  vm.ports = vm.ports || [{}, {}];
  vm.ports[outputs] = {};
  for (const p of (outputs ? vm.access.outputs : vm.access.inputs).values()) {
    if (p.state === "disconnected") continue;
    let n = p.name || "MIDI device";
    if (/Midi Through/i.test(n)) continue;
    seen[n] = (seen[n] || 0) + 1;
    if (seen[n] > 1) n += " #" + seen[n];
    vm.ports[outputs][n] = p;
    names.push(n);
  }
  return stringToNewUTF8(names.join("\n"));
});
EM_JS(void, web_midi_set, (int outputs, const char* cname, int on), {
  const vm = Module.vibeMidi, name = UTF8ToString(cname);
  if (!vm || !vm.ports) return;
  const open = outputs ? vm.openOut : vm.openIn, port = vm.ports[outputs][name];
  if (on && port && open.get(name) !== port) {
    if (!outputs) {
      port.onmidimessage = (e) => {
        const d = e.data;
        if (d.length >= 3) _vibempp_midi_msg(d[0], d[1], d[2]);
      };
    }
    if (port.open) port.open().catch(() => {});
    open.set(name, port);
  } else if (!on && open.has(name)) {
    const p = open.get(name);
    if (!outputs) p.onmidimessage = null;
    open.delete(name);
  }
});
// drop open ports that are no longer listed (unplugged)
EM_JS(void, web_midi_prune, (), {
  const vm = Module.vibeMidi;
  if (!vm || !vm.ports) return;
  for (const [i, open] of [vm.openIn, vm.openOut].entries())
    for (const name of [...open.keys()])
      if (vm.ports[i][name] !== open.get(name)) {
        if (i === 0) open.get(name).onmidimessage = null;
        open.delete(name);
      }
});
EM_JS(void, web_midi_send, (int a, int b, int c), {
  const vm = Module.vibeMidi;
  if (!vm) return;
  for (const p of vm.openOut.values()) {
    try { p.send([a, b, c]); } catch (e) {}
  }
});
EM_JS(int, web_midi_out_count, (), { return Module.vibeMidi ? Module.vibeMidi.openOut.size : 0; });

static std::vector<std::string> split_lines(char* raw) {
  std::vector<std::string> v;
  std::string s = raw;
  free(raw);
  for (size_t i = 0; i < s.size();) {
    size_t nl = s.find('\n', i);
    if (nl == std::string::npos) nl = s.size();
    if (nl > i) v.push_back(s.substr(i, nl - i));
    i = nl + 1;
  }
  return v;
}
#endif

struct MidiIn::Impl {
#ifdef VIBEMPP_HAVE_RTMIDI
  // open handles, by port name (only enabled ports are open)
  std::map<std::string, std::unique_ptr<RtMidiIn>> in;
  std::map<std::string, std::unique_ptr<RtMidiOut>> out;
#endif
  Synth* synth = nullptr;
  uint32_t src = 0;
  bool started = false;
};

MidiIn::MidiIn() : impl_(std::make_unique<Impl>()) {}
MidiIn::~MidiIn() { close_all(); }

bool MidiIn::available() const {
#if defined(VIBEMPP_HAVE_RTMIDI) || defined(__EMSCRIPTEN__)
  return true;
#else
  return false;
#endif
}

std::string MidiIn::status() const {
#ifdef __EMSCRIPTEN__
  if (!impl_->started) return {};
  switch (web_midi_state()) {
    case 1: return "Waiting for the browser's MIDI permission…";
    case 2: return "The browser blocked MIDI access: allow it in the site's settings, then reload.";
    case 3: return "This browser has no Web MIDI (Chrome, Edge and Firefox do).";
    default: return {};
  }
#else
  return {};
#endif
}

void MidiIn::handle(const std::vector<unsigned char>& msg) {
  if (msg.size() < 3) return;
  const uint8_t st = msg[0] & 0xF0, d1 = msg[1], d2 = msg[2];
  if ((msg[0] & 0x0F) == 9 && (st == 0x90 || st == 0x80) && ignore_drums_.load(std::memory_order_relaxed)) return;
  MidiNote ev{-1, 0, false, false};
  if (st == 0x90 || st == 0x80) {
    // MPP: key index = note - 21 (A0)
    const int key = int(d1) - 21;
    if (key < 0 || key >= kNumKeys) return;
    ev = {key, d2 / 127.f, st == 0x90 && d2 > 0, false};
    // Note-ons go straight to the synth for minimum latency; the UI thread
    // still handles network, visuals and note-offs.
    if (ev.on && direct_.load(std::memory_order_relaxed) && impl_->synth)
      ev.sounded = impl_->synth->post(1, {0, impl_->src, uint8_t(key), SynthEvent::On, ev.vel});
  } else if (st == 0xB0 && d1 == 64) {
    ev = {-1, 0, d2 >= 64, false};
  } else {
    return;
  }
  queue_.push(ev);
}

int MidiIn::open_all(Synth* synth, uint32_t src_id, std::set<std::string> inputs_off,
                     std::set<std::string> outputs_on) {
  close_all();
  impl_->synth = synth;
  impl_->src = src_id;
  impl_->started = true;
  want_in_off_ = std::move(inputs_off);
  want_out_on_ = std::move(outputs_on);
#ifdef __EMSCRIPTEN__
  g_web_midi = this;
  web_midi_request();  // asynchronous: ports appear on a later refresh()
#endif
  refresh();
  return int(inputs_.size() + outputs_.size());
}

void MidiIn::close_all() {
  all_notes_off();
#ifdef VIBEMPP_HAVE_RTMIDI
  impl_->in.clear();
  impl_->out.clear();
#endif
#ifdef __EMSCRIPTEN__
  for (auto& p : inputs_) web_midi_set(0, p.name.c_str(), 0);
  for (auto& p : outputs_) web_midi_set(1, p.name.c_str(), 0);
  if (g_web_midi == this) g_web_midi = nullptr;
#endif
  inputs_.clear();
  outputs_.clear();
  impl_->started = false;
}

namespace {
// Keeps ports (and their on/off state) matched by name across rescans; new
// ports get default_on(name). True if the list changed.
template <class DefaultOn>
bool reconcile(std::vector<MidiPort>& ports, const std::vector<std::string>& names, DefaultOn default_on) {
  std::vector<MidiPort> next;
  for (auto& n : names) {
    auto it = std::find_if(ports.begin(), ports.end(), [&](const MidiPort& p) { return p.name == n; });
    next.push_back(it != ports.end() ? *it : MidiPort{n, default_on(n)});
  }
  const bool changed = next.size() != ports.size() ||
                       !std::equal(next.begin(), next.end(), ports.begin(),
                                   [](const MidiPort& a, const MidiPort& b) { return a.name == b.name; });
  ports = std::move(next);
  return changed;
}
}  // namespace


#ifdef VIBEMPP_HAVE_RTMIDI
namespace {
template <class Api>
std::vector<std::string> port_list(Api& probe) {
  std::vector<std::string> v;
  const unsigned n = probe.getPortCount();
  for (unsigned i = 0; i < n; i++) {
    std::string name = probe.getPortName(i);
    if (name.find("Midi Through") != std::string::npos) continue;
    if (name.find("vibempp") != std::string::npos) continue;  // our own ports
    v.push_back(name);
  }
  return v;
}
template <class Api>
int index_of(Api& probe, const std::string& name) {
  const unsigned n = probe.getPortCount();
  for (unsigned i = 0; i < n; i++)
    if (probe.getPortName(i) == name) return int(i);
  return -1;
}
}  // namespace
#endif

bool MidiIn::refresh() {
  if (!impl_->started) return false;
#ifdef __EMSCRIPTEN__
  {
    const auto in_names = split_lines(web_midi_list(0)), out_names = split_lines(web_midi_list(1));
    bool changed = reconcile(inputs_, in_names, [&](const std::string& n) { return !want_in_off_.count(n); });
    changed |= reconcile(outputs_, out_names, [&](const std::string& n) { return want_out_on_.count(n) > 0; });
    web_midi_prune();
    for (auto& p : inputs_) web_midi_set(0, p.name.c_str(), p.enabled);
    for (auto& p : outputs_) web_midi_set(1, p.name.c_str(), p.enabled);
    return changed;
  }
#endif
#ifdef VIBEMPP_HAVE_RTMIDI
  try {
    RtMidiIn pin(RtMidi::UNSPECIFIED, "vibempp probe");
    RtMidiOut pout(RtMidi::UNSPECIFIED, "vibempp probe");
    const auto in_names = port_list(pin), out_names = port_list(pout);
    bool changed = reconcile(inputs_, in_names, [&](const std::string& n) { return !want_in_off_.count(n); });
    changed |= reconcile(outputs_, out_names, [&](const std::string& n) { return want_out_on_.count(n) > 0; });
    // open what's enabled, close what's gone or disabled
    std::erase_if(impl_->in, [&](auto& kv) {
      return std::none_of(inputs_.begin(), inputs_.end(),
                          [&](const MidiPort& p) { return p.enabled && p.name == kv.first; });
    });
    std::erase_if(impl_->out, [&](auto& kv) {
      return std::none_of(outputs_.begin(), outputs_.end(),
                          [&](const MidiPort& p) { return p.enabled && p.name == kv.first; });
    });
    for (auto& p : inputs_) {
      if (!p.enabled || impl_->in.count(p.name)) continue;
      const int idx = index_of(pin, p.name);
      if (idx < 0) continue;
      auto port = std::make_unique<RtMidiIn>(RtMidi::UNSPECIFIED, "vibempp");
      port->setCallback(
          [](double, std::vector<unsigned char>* msg, void* user) {
            if (msg) static_cast<MidiIn*>(user)->handle(*msg);
          },
          this);
      port->ignoreTypes(true, true, true);
      port->openPort(unsigned(idx), "vibempp in");
      impl_->in[p.name] = std::move(port);
    }
    for (auto& p : outputs_) {
      if (!p.enabled || impl_->out.count(p.name)) continue;
      const int idx = index_of(pout, p.name);
      if (idx < 0) continue;
      auto port = std::make_unique<RtMidiOut>(RtMidi::UNSPECIFIED, "vibempp");
      port->openPort(unsigned(idx), "vibempp out");
      impl_->out[p.name] = std::move(port);
    }
    return changed;
  } catch (const std::exception& e) {
    SDL_Log("vibempp: MIDI unavailable: %s", e.what());
  }
#endif
  return false;
}

void MidiIn::set_input_enabled(size_t i, bool on) {
  if (i >= inputs_.size()) return;
  inputs_[i].enabled = on;
  if (on) want_in_off_.erase(inputs_[i].name);
  else want_in_off_.insert(inputs_[i].name);
  refresh();
}

void MidiIn::set_output_enabled(size_t i, bool on) {
  if (i >= outputs_.size()) return;
#ifdef __EMSCRIPTEN__
  if (!on)  // don't leave notes hanging on the device
    for (int ch = 0; ch < 16; ch++) web_midi_send(0xB0 | ch, 123, 0);
#endif
#ifdef VIBEMPP_HAVE_RTMIDI
  if (!on)  // don't leave notes hanging on the device
    if (auto it = impl_->out.find(outputs_[i].name); it != impl_->out.end())
      for (unsigned char ch = 0; ch < 16; ch++) {
        std::vector<unsigned char> m{static_cast<unsigned char>(0xB0 | ch), 123, 0};
        try {
          it->second->sendMessage(&m);
        } catch (...) {
        }
      }
#endif
  outputs_[i].enabled = on;
  if (on) want_out_on_.insert(outputs_[i].name);
  else want_out_on_.erase(outputs_[i].name);
  refresh();
}

std::set<std::string> MidiIn::inputs_off() const { return want_in_off_; }
std::set<std::string> MidiIn::outputs_on() const { return want_out_on_; }

void MidiIn::send_note(int key, float vel, bool on) {
#ifdef VIBEMPP_HAVE_RTMIDI
  if (impl_->out.empty() || key < 0 || key >= kNumKeys) return;
  const auto v = static_cast<unsigned char>(std::clamp(int(std::lround(vel * 127)), 1, 127));
  std::vector<unsigned char> m{static_cast<unsigned char>(on ? 0x90 : 0x80), static_cast<unsigned char>(key + 21),
                               static_cast<unsigned char>(on ? v : 0)};
  for (auto& [name, port] : impl_->out) {
    try {
      port->sendMessage(&m);
    } catch (...) {
    }
  }
#elif defined(__EMSCRIPTEN__)
  if (key < 0 || key >= kNumKeys || !web_midi_out_count()) return;
  const int v = std::clamp(int(std::lround(vel * 127)), 1, 127);
  web_midi_send(on ? 0x90 : 0x80, key + 21, on ? v : 0);
#else
  (void)key, (void)vel, (void)on;
#endif
}

bool MidiIn::has_outputs() const {
#ifdef __EMSCRIPTEN__
  return web_midi_out_count() > 0;
#elif defined(VIBEMPP_HAVE_RTMIDI)
  return !impl_->out.empty();
#else
  return false;
#endif
}

void MidiIn::all_notes_off() {
#ifdef __EMSCRIPTEN__
  if (web_midi_out_count())
    for (int ch = 0; ch < 16; ch++) web_midi_send(0xB0 | ch, 123, 0);
#endif
#ifdef VIBEMPP_HAVE_RTMIDI
  for (auto& [name, port] : impl_->out)
    for (unsigned char ch = 0; ch < 16; ch++) {
      std::vector<unsigned char> m{static_cast<unsigned char>(0xB0 | ch), 123, 0};
      try {
        port->sendMessage(&m);
      } catch (...) {
      }
    }
#endif
}

}  // namespace mpp
