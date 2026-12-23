# vibempp

> **⚠ Vibecoded.** This project was written almost entirely by an AI coding assistant (Claude),
> directed and tested by a human. The code hasn't had a careful line-by-line human review. Expect
> rough edges, and read the code before you trust it with anything important.

A native C++23 client for [Multiplayer Piano](https://multiplayerpiano.net) (MPP.net).
It speaks the MPP.net websocket protocol directly (no browser, no JS engine),
renders with SDL3 (GPU-accelerated) and synthesizes its own piano sound.

## Features

- **Piano**: 88 keys, MPP's QWERTY layout (Shift = +1 octave, Ctrl/Caps = −1, Alt = +2),
  arrows to transpose, Space for the sustain pedal, Backspace for auto-sustain, mouse playing
  (velocity from where you click on the key), MIDI keyboards (all ALSA ports, sustain pedal CC64).
  Remote notes are scheduled with MPP's 1000 ms jitter buffer and drawn as colored key presses and blips.
- **Room**: participant name badges that pop up when someone plays (tags, crown resting on the badge, VANISH tag),
  live cursors with names, dropped-crown animation (click it to claim), room colors that fade (ease-in-out)
  between rooms, the site's note quota strip along the bottom edge (drops at once, refills over 2 s),
  "only owner can play" (crownsolo). Server notifications appear next to the element their CSS `target`
  names (`#piano`, `#room`, `#sound-btn`...), or at the top when it is unknown.
- **Chat**: full-width history like the site (fades out when closed), DMs (in each person's name colour; admins also see DMs between others), word wrap,
  Unicode/CJK/emoji, per-user mute, dark name colors lightened for readability.
  MPP.net formatting: `**bold**`, `*italic*`, `__underline__`, `~~strike~~`, `` `code` ``,
  `||spoiler||` (fades open on hover, click to keep open; the "Unspoiler" setting shows them as red text), clickable links, and `\` to escape.
  Mentions: type `@Name` (Tab completes) and it is sent as the site's `@<id>`; mentions show as
  names, a mention of you as a pill, and a background window flashes with "You were mentioned!".
  Replies: the ↩ button left of every message (or a click / right-click on the message), with chat open or closed; a
  "Replying to" bar shows above the input (Esc or ✕ cancels). Replies show a quote of the message
  they answer; click the quote to scroll to the original. Text fields have a
  caret and selection: Ctrl+A/C/X/V, Shift+arrows, Home/End, Ctrl+←/→, Ctrl+Backspace/Delete, mouse drag.
- **Sounds**: SoundFont 2 (`.sf2`) playback or the built-in synthesized piano, picked from the ♪ menu
  in the bottom bar. Fonts are found in `~/.local/share/vibempp/soundfonts`, `~/.local/share/soundfonts`,
  `~/Documents`, `~/Music` and `/usr/share/soundfonts`; `MPPClassic.sf2` is the default when present.
  Multi-preset (GM) fonts list their presets. `--sound FILE|builtin` picks one from the command line.
  You can also **drag a `.sf2` onto the window**: an overlay shows while you drag, then a notice says
  it's loading and whether it worked (other files are refused with a message). The file is used where it is.
- **Rooms**: room selector (the room's color, ◀ ▶ to go back/forward through rooms visited), room list
  (`+ls`/`-ls`, with the site's no-chat/crownsolo icons), new room, room settings and drop/give crown for
  the owner, kickban, Play Alone like the site (a hidden `Room<random>` with an invite link), auto-reconnect.
  New rooms send only `visible`, so the server picks the color.
- **Sidebars**, like VS Code's: ◧ Sidebar (far left of the bottom bar, or Tab) shows the primary sidebar on
  the left, ◨ (far right, or Shift+Tab) the secondary one on the right; the room view sits between them.
  Chat, Rooms, People, MIDI, Settings, Room (settings), Admin Panel (staff only), New Room, Name & Color and
  Site Ban (staff) can be docked: each dialog has ⇥ and a draggable title (questions like "Clear chat?" only
  move). Drag a tab onto
  another panel to share its tabs, onto its top or bottom edge to split the sidebar (drag the divider to share
  the height), onto a window edge to dock on that side, or out over the room to float it again (also ⇱).
  Floating windows' titles drag into a sidebar too. Drag a sidebar's inner edge to resize it (double-click:
  default width). The layout is saved. An unsent message stays in the box when you close chat.
  Floating windows also have a ⇥ button that docks them. Docked People replaces the names along the top;
  docked Chat has a row of switches for its settings (timestamps, IDs, name colors, …) along its top.
- **Free windows**: drag a panel (its tab, or a dialog's title) over the room and drop it: it becomes a
  window there. Move it by its title, resize it from its corner; ⇥ docks it, ✕ closes it. Dragged over a
  sidebar it docks as usual. Panels in the ⋯ menu (and Settings, Room Settings, MIDI) close when chosen
  again while showing, like VS Code's views. Windows grow in when opened and shrink away when closed
  (off with Reduce motion); a window shown on a smaller screen is fitted to it without losing where you put it.
- **Log** panel (⋯ menu, or dock it): people joining and leaving, and name and color changes, each kind
  switchable (colors start off: rainbow names and bots with their ping in their name change constantly).
  Each entry shows the person's short user ID; click it to copy the full one.
- **Console**: chat (and DMs) and the Log's events are also printed as timestamped lines to the terminal, or
  the browser console on the web (Settings → General → Log chat to the console, on by default).
- **Room Settings** (dialog or panel): visible, hide who's here (`noindex`), chat, no cussing, only the
  owner can play, allow bots (`allowBots`), the colors (the second one optional) previewed on the room
  while you edit them, and the player limit. Apply lights up once something changed; read only unless
  you own the room.
- **Admin Panel** (staff only): the staff actions as a grid of buttons that fits its width, including
  "Hide Hidden Rooms" (also in Settings → General), which leaves hidden rooms out of the room list for
  screensharing, and "Hide Others' DMs" (also in Settings → Chat), which keeps DMs between other people
  (socialspy) out of chat.
- **AFK badges** like the site's, on the names of people who are away (Settings → Room to hide them).
- **Volume**: speaker (click to mute), slider (drag or mouse wheel) and percentage, in the bottom bar
  and in the ♪ and Settings menus.
- **Bottom bar**: on narrow windows the status text goes first, then the slider shrinks, then buttons
  that don't fit (and finally the volume) move into a "⋯" menu, so everything stays reachable.
- **MIDI In/Out**: like the site's button and "MIDI Connections" dialog: every input and output listed,
  click one to switch it ON/OFF (inputs start on, outputs off; remembered per device). Outputs get every
  note heard in the room (your own too, unless turned off in Settings → Sound). Devices plugged in later
  show up by themselves.
- **Staff controls**, shown only with the matching permission from `hi`, like the site: Clear Chat,
  Get Crown, Vanish, Room Settings anywhere (bottom bar); Give crown, Kickban, Site ban (with the site's
  reasons and durations), Set color, Set name (participant menu).
- **Participant menu**: the full user ID (click to copy); click your own name for name and color.
- **Settings** (tabbed, like the site's Client Settings): General (sidebars, "Rejoin the last room on
  launch" (off: vibempp starts in the lobby), flash on mention, drawings), Chat (style: Classic, like the site, or Discord: avatars, the name above each
  message, a sender's messages in a row grouped; timestamps, user IDs, new messages sliding in (on by default),
  message text in the sender's name color (on by default), no colors, unspoiler, hide chat, the switches on
  floating chat, cancel DMs), Room (hide bots, AFK badges, hide cursors, own cursor, "Only move cursor with
  Shift pressed", smooth cursors, "Force background color(s)" with your two colors (the site's dark ones by
  default), snowflakes, on by default in December; the site's "N people are playing", off by default, in a
  corner of your choice), Sound (note names, hide piano, auto sustain, transpose,
  volume, instrument, ignore MIDI drum channel 10, MIDI output, devices), Appearance (window, UI scale, the bar along
  the bottom (default) or the top, dark or light UI, text shadow, accent color), Performance (VSync, frame rate limit, reduce motion, overlay),
  Hats, Account (server URL, token).
  Saved in `~/.config/vibempp/config` (mode 0600).
- **Room notices**: like the site, "This room is set to "only the owner can play."" / "no cussing." (and
  "lyrical notes." if a server sends that setting) fade in above the piano.
- **Fonts**: characters no loaded font has (rare scripts in names, etc.) are looked up with fontconfig
  and the matching installed font is added as a fallback, so they don't show as boxes.
- **Site images**: the crown, cursor, room-list arrow and icons, and the volume wedge are loaded at run time
  from a checkout of the official frontend (`~/source/repos/frontend/client`, or `--site-assets DIR`).
  They are not copied into this repo (that code is GPL-3.0); without them vibempp draws its own.
- **Piano**: keys drawn like the site's canvas (rounded outlines in fixed device pixels, deliberately not
  DPI-scaled, just as the site isn't), dip down and back on each note, with the players' colored blips,
  and the site's soft drop shadows (key-shaped, blur 3× the key travel, black keys' offset to the right).
- **Hats** ([MPP hats](https://github.com/Hri7566/hats)): speaks the userscript's `custom` protocol
  (`+custom`, `hat_query` / `hat_query_reply` / `hat_change`; queries paced to 10/s for the server's custom
  quota). Hats show on name badges, cursors and chat; pick yours in Settings → Hats. Names come from
  `hats.yml` and images from `assets/` of a local checkout (`~/source/repos/hats`, or config `hats_dir`).
- **Drawings** (off by default; Settings → General → "Show and make drawings"): the "Multiplayer Piano
  Optimizations [Drawing]" userscript's `custom` protocol (`data.drawboard`, base64). Shows the lines,
  chains, triangles, ellipses, text and polygons others draw, fading out like the script. Shift+drag draws
  in your color, Ctrl+drag erases your own and others' shapes (like the script), sent in batches every
  200 ms. "Hide drawings" in someone's participant menu hides theirs; "Hide all bots" hides bots'. Not
  supported: the binary `custom` variant; text uses Noto (serif and cursive fall back to sans/italic).
  Choosing "None" can't take a hat back off other script users' screens (the script has no "no hat").
- **Button icons**: "Show button icons" (Settings → Appearance, off by default) puts the mpp-icons pixel
  icons in the bottom bar and its "⋯" menu, loaded from `~/Documents/mpp-icons` (or config `icons_dir`).
- **Top right**: the version (from CMake's project version), connection status and ping, room and
  player count, and the live note rate; name badges wrap before it. Cursor labels carry the crown like
  the site (inline after the name, straddling the label's top edge, sized to the label). Clicking a chat
  ID copies the full `_id` ("Copied" for 2.5 s). "Hide piano" fades the piano out and back in.
- **Cursor**: moves are sent within mppnet's server quota (10 per 500 ms, the backend's `Quota`), so none
  are dropped; your own cursor shows those sent positions, as everyone else sees it.
- **Built-in performance tooling**: F3 overlay, `--bench` JSON reports, synthetic load, a mock server.

## Build

Dependencies (Arch package names): `sdl3 sdl3_ttf simdjson openssl rtmidi catch2 cmake ninja`.
RtMidi and Catch2 are optional.

```sh
cmake -S . -B build -G Ninja
ninja -C build
./build/vibempp
```

### In the browser (WebAssembly)

The same client compiles to a web page with [Emscripten](https://emscripten.org):

```sh
git clone https://github.com/emscripten-core/emsdk ~/emsdk && ~/emsdk/emsdk install latest && ~/emsdk/emsdk activate latest
source ~/emsdk/emsdk_env.sh
emcmake cmake -S . -B build-web -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-web
python3 build-web/serve.py        # http://localhost:8000/
```

`build-web/` (`index.html`, `index.js`, `index.wasm`, `index.data`, `fonts/`) can be put on any static
host: the build uses no threads, so no special headers are needed. Options go in the page URL instead of
the command line, e.g. `http://localhost:8000/?url=ws://127.0.0.1:8765&no-login` against the mock server.

- Rendering is the same SDL renderer on WebGL; the browser's WebSocket does TLS and sends the page's Origin.
- Settings are kept in the browser's `localStorage` (`vibempp_config`), saved when the page is hidden or
  closed. The token lives in `localStorage.token`, the same key the site uses, so a build hosted on the
  site's origin picks up the site's login.
- Copy and paste use the system clipboard (Ctrl+C/X/V; the token screen's Paste button may ask for permission).
- Emoji are drawn by the browser's own emoji font, since the WebAssembly FreeType has no colour bitmaps.
- SoundFonts: drop `.sf2` files on the page. They're kept in the browser (IndexedDB) and listed in the
  ♪ menu from then on, along with the bundled one; hover one there and click × to remove it.
- MIDI devices work through Web MIDI (Chrome, Edge, Firefox) once the browser's permission prompt is
  allowed; the chosen ports are remembered and reopened. Use them in MIDI In/Out like natively.
- Noto Sans and small script fonts are bundled; the CJK and emoji fonts download in the background and text
  picks them up when they arrive. Without fontconfig, missing characters are looked up in the bundled fonts.
- Bundled at build time if present (see `cmake/web.cmake`): the site's crown/cursor images
  (`VIBEMPP_WEB_SITE_ASSETS`, **GPL-3.0**), mpp-icons, hats, and `~/Documents/MPPClassic.sf2`. Check that you
  may redistribute these before hosting a build publicly.
- Not in the browser build: Discord login (it needs a local listener), the Fullscreen setting (use the
  browser's F11), and the frame-rate cap (the browser paces frames). Audio uses a 1024-frame buffer since it
  runs on the page's main thread; browsers start it after your first click or key press.

## Connecting to MPP.net

```sh
./build/vibempp                                   # opens the login screen
./build/vibempp --room "My room" --token <TOKEN>  # skips it
```

On startup a **login screen** asks for your token and the server URL. Paste the token with Ctrl+V or
the Paste button; surrounding quotes from the devtools console are removed. Press Enter to connect,
or Esc / Offline to play alone. "Remember token" saves the token and URL to the config file; when it
is unchecked, the token is used for this session only. The screen is skipped for `--token`,
`--offline`, `--bench` and `--synthetic`. Use `--login` to force it, or `--no-login` to connect
straight away with the saved token.

MPP.net sends a JavaScript anti-bot challenge (`b`) when you connect. vibempp does not run it.
It answers like a bot client: `hi` plus your token (or a Discord login code).

mpp-server-dev2 servers with `browserChallenge: basic` send a challenge whose
meaning is known: it returns `"bot"` outside a browser, or the browser's user agent. vibempp answers it
truthfully instead of running it: natively `code: "bot"` (the server lets you in with a temporary BOT
tag), and in the browser build the real answer from `navigator.userAgent`. Without an answer the
server disconnects non-bot accounts ("Using bots outside of a browser without authorization").

> **⚠ Antibot warning.** MPP.net automatically bans accounts that connect from outside a browser
> without staff permission (24 hours, "Using bots outside of a browser without authorization"). That
> includes your own browser token used from vibempp. Unless MPP.net staff have given your account
> permission to use third-party clients (`antibot.bypass`, e.g. the bot rank), connecting with vibempp
> may get you banned. **vibempp and its authors are not responsible for any ban.** Before the first
> connection to MPP.net, vibempp shows this warning on its own page and only continues after
> "Yes, I am aware" (saved as `antibot_ack=1`; the green "No" button does nothing). Settings → Account
> can show it again. Other servers (e.g. a local one) skip it.

**Log in with Discord** (login screen or Settings → Account) works like the site's button. vibempp
listens on `http://127.0.0.1:53134`, opens Discord's authorize page in your browser, and receives the
redirect there. It then connects with that address as its `Origin`, because the backend redeems the
code with `redirect_uri = Origin + "/?callback=discord"`, and sends `hi` with
`login: {type: "discord", code}`. The server answers with a token, which is saved like any other.
This needs `http://127.0.0.1:53134/?callback=discord` registered as a redirect URI on the Discord
application. Config keys `discord_port` and `discord_client_id` (default: the site's public client
id) change them.

The token is stored in the config file after the first use. For other servers (for example a local
mpp-server), use `--url ws://host:port --origin ''`.

## Controls

| Key | Action |
| --- | --- |
| letters/numbers | play (MPP layout) |
| Shift / Ctrl, Caps / Alt | +1 / −1 / +2 octaves while held |
| ← → ↑ ↓ | transpose by a semitone / octave |
| Space | sustain pedal |
| Backspace | toggle auto-sustain |
| Enter / Esc | open chat and send / close |
| F3 | performance overlay |
| Tab / Shift+Tab | primary / secondary sidebar on/off (in a text box: complete an @mention, or leave the box) |
| Shift+drag / Ctrl+drag | draw / erase (with Drawings on) |
| F11 / Alt+Enter | fullscreen (desktop; also in Settings → Appearance) |
| Ctrl + = / − / 0 | UI scale up / down / reset (also a slider in Settings → Appearance) |
| click a name | mute notes/chat, DM, copy ID, staff actions (yours: name & color) |
| ◧ Sidebar / ◨ | primary / secondary sidebar on/off |
| ♪ button | choose the sound (SoundFont or built-in piano) |

## Testing and benchmarking

```sh
./build/unit_tests                          # protocol, framing, client state, quota, synth
./build/mpp_bench                           # micro benchmarks
tests/net_sweep.sh build 8 60               # headless client vs mock server, escalating load
tests/app_sweep.sh build 10                 # full app under Xvfb (software GL)
VIDEO=offscreen tests/app_sweep.sh build 8 --no-vsync   # full app on the GPU, no window
./build/mock_server --port 8765 --bots 100 --nps 5000 --chat-ps 5 &   # play against fake bots
# mock options: --admin (every staff permission; also lists hidden rooms and sends DMs between others, some bot-to-bot), --room-notices (crownsolo/no cussing/lyrical rooms),
# --same-account (every client shares one participant id, like one account in several tabs), --hats (bots answer
# hat queries with a hat), --custom-ids (bots get ids like "bot3", as some accounts do), --session-ids (participant "id" differs
# from user "_id"), --notify-target '#piano' (a positioned server notification on join), --afk (every third bot is away)
./build/vibempp --url ws://127.0.0.1:8765 --origin '' --stats

# sanitizers / fuzzing
cmake -S . -B build-asan -G Ninja -DVIBEMPP_SANITIZE=address,undefined && ninja -C build-asan
cmake -S . -B build-tsan -G Ninja -DVIBEMPP_SANITIZE=thread && ninja -C build-tsan
CC=clang CXX=clang++ cmake -S . -B build-fuzz -G Ninja -DVIBEMPP_FUZZ=ON \
  -DVIBEMPP_SANITIZE=address,undefined -DCMAKE_CXX_FLAGS=-fsanitize=fuzzer-no-link && ninja -C build-fuzz
./build-fuzz/fuzz_parser tests/corpus/parser -max_total_time=300
```

`vibempp --bench N` runs for N seconds and prints a JSON report: frame-time percentiles,
message and note throughput, parse cost, queue latency, synth DSP load, CPU and memory.
`--synthetic N --synthetic-nps R` generates load locally without any server.
Results are in [docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Layout

```
src/net      RFC 6455 framing + TLS websocket client (OpenSSL, own I/O thread)
src/proto    simdjson parser -> typed messages; allocation-light JSON writer
src/core     MPP client state machine (time sync, note buffering, quota, reconnect)
src/audio    SoundFont 2 loader, additive piano synthesis (precomputed per key), lock-free voice mixer
             (sampled voices: linear-interpolated resampling, loops, SF2 volume envelope)
src/app      SDL3 UI, text cache (SDL3_ttf + scalable color emoji), audio out, MIDI in
tests        unit tests, benchmarks, mock server, fuzz targets, sweep scripts
```

Threads: the UI thread runs the client, visuals and rendering. The network thread does the
socket, TLS, frame decoding *and* JSON parsing, and hands typed messages to the UI under one
short mutex. The audio thread renders voices from events delivered through lock-free SPSC queues.
The MIDI thread sends note-ons straight to the synth for the lowest latency.
