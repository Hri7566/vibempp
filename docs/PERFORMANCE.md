# Performance and robustness results

Machine: Ryzen 7 7700X (16 threads), 30 GiB RAM, Arch Linux, GCC 16.2, `RelWithDebInfo` (-O2).
"GPU" runs use SDL's offscreen video driver through EGL on the Ryzen iGPU (radeonsi), with no window.
"Xvfb" runs use llvmpipe software OpenGL: a pessimistic, CPU-only renderer.
Audio ran on SDL's dummy driver, which calls the synth in real time, so DSP load is real.
All load came from `mock_server`, a local MPP-protocol server that simulates bots.

## Load profiles

| profile | bots | cursor Hz | note-ons/s | chat/s | joins+leaves/s | renames/s |
| --- | --- | --- | --- | --- | --- | --- |
| normal | 30 | 20 | 500 | 1 | 0.2 | 0.2 |
| busy | 100 | 20 | 5 000 | 5 | 1 | 1 |
| black-midi | 100 | 20 | 50 000 | 5 | 1 | 1 |
| huge-room | 500 | 30 | 20 000 | 20 | 10 | 10 |
| extreme | 500 | 60 | 200 000 | 50 | 20 | 20 |

A busy real MPP.net lobby is somewhere between *normal* and *busy*. Every note-on is followed by a
note-off, so the "notes/s" columns below count twice the note-on rate.

## Full app, uncapped frame rate, GPU (`VIDEO=offscreen tests/app_sweep.sh build 8 --no-vsync`)

| load | fps | frame p50 ms | p99 ms | max ms | update p99 ms | msgs/s | note events/s | synth DSP % | CPU % (1 core) | anon MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| normal | 4712 | 0.08 | 1.99 | 5.1 | 0.00 | 635 | 875 | 1.1 | 66 | 72 |
| busy | 2951 | 0.20 | 1.77 | 6.9 | 0.01 | 2153 | 8750 | 5.0 | 88 | 77 |
| black-midi | 2936 | 0.20 | 1.75 | 6.6 | 0.04 | 2189 | 87490 | 9.4 | 92 | 79 |
| huge-room | 1136 | 0.88 | 1.15 | 10.3 | 0.03 | 15080 | 35000 | 8.8 | 132 | 85 |
| extreme | 1051 | 0.95 | 1.43 | 10.1 | 0.47 | 28430 | 350000 | 6.8 | 129 | 87 |

Even the extreme profile needs under 1 ms per frame, which is about 6% of a 60 Hz frame budget.
CPU % is high only because the frame rate is uncapped.

The table above used the built-in piano. The same sweep with the later UI (rich-text chat with
markdown, full-width chat, outlined cursors) and the default MPPClassic SoundFont:

| load | fps | frame p50 ms | p99 ms | max ms | synth DSP % | peak voices | anon MiB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| normal | 4444 | 0.09 | 1.89 | 4.7 | 5.7 | 447 | 46 |
| busy | 2659 | 0.24 | 1.65 | 8.2 | 7.5 | 447 | 51 |
| black-midi | 2615 | 0.25 | 1.56 | 6.2 | 14.4 | 447 | 54 |
| huge-room | 964 | 1.03 | 1.44 | 13.1 | 11.5 | 447 | 60 |
| extreme | 894 | 1.11 | 1.67 | 11.3 | 12.8 | 447 | 64 |

Frames cost ~15% more at the extreme load (more geometry and text per frame), still about 7% of a
60 Hz frame budget. Memory is lower because the 30 MiB piano tables are only generated when the
built-in piano is selected.

## Full app, vsync, software rendering (`tests/app_sweep.sh build 8`)

| load | fps | frame p99 ms | max ms | update p99 ms | CPU % | anon MiB |
| --- | --- | --- | --- | --- | --- | --- |
| normal | 59.9 | 16.86 | 16.9 | 0.04 | 85 | 101 |
| busy | 59.9 | 16.67 | 16.7 | 0.12 | 119 | 107 |
| black-midi | 59.9 | 16.67 | 16.7 | 0.54 | 121 | 110 |
| huge-room | 59.9 | 16.67 | 17.2 | 0.35 | 250 | 130 |
| extreme | 59.9 | 16.67 | 19.6 | 2.54 | 258 | 135 |

No frame took two vblanks (the worst frame is 19.6 ms), even when every pixel is rasterized on the CPU.
Most of the CPU and memory here belongs to llvmpipe. Under Xvfb, ~120 MiB of RSS is Mesa/libLLVM code.

## Headless client throughput (`tests/net_sweep.sh build 8 60`, plus two heavier runs)

The client core (network thread: TLS/ws/JSON; UI thread: `update()` at 60 Hz), without rendering:

| load | msgs/s | note events/s | MiB/s in | update p99 | note msg age avg / max |
| --- | --- | --- | --- | --- | --- |
| normal | 727 | 1 006 | 0.07 | 0.01 ms | 0.3 / 8.5 ms |
| busy | 2 467 | 10 063 | 0.4 | 0.02 ms | -0.3 / 8.9 ms |
| black-midi | 2 512 | 100 630 | 2.6 | 0.06 ms | 0.8 / 10.0 ms |
| huge-room | 17 300 | 40 256 | 2.1 | 0.09 ms | -0.2 / 9.0 ms |
| extreme | 32 615 | 402 552 | 12 | 0.30 ms | 7.8 / 17.6 ms |
| 2000 bots × 60 Hz, 500k note-ons/s | 131 031 | 1 006 351 | 33 | 0.72 ms | 18 / 32 ms |
| 4000 bots × 60 Hz, 1M note-ons/s | 260 054 | 2 013 005 | 67 | 1.80 ms | 34 / 55 ms |

"Note msg age" is the time from the server timestamp to handling on the UI thread. MPP schedules
playback 1000 ms after that timestamp, so even at 2M note events/s the client is ~950 ms ahead of
when the sound has to start. The server's send backlog never grew in any run, so the client kept up.
(The small negative averages are clock-offset estimation error, under 1 ms.)

## Micro benchmarks (`./build/mpp_bench`)

| benchmark | result |
| --- | --- |
| parse `m` (cursor) | 103 ns, 9.7 M msg/s |
| parse `n` (20 notes) | 1.07 µs, 563 MiB/s |
| parse `ch` (100 participants) | 16 µs |
| parse `ls` (300 rooms) | 73 µs, 849 MiB/s |
| parse + dispatch, mixed realistic stream | 318 ns/msg, 3.1 M msg/s |
| write `n` (20 notes) | 520 ns |
| ws decode, small frames | 4.7 ns/frame, 14 GiB/s |
| ws decode, 1 MiB masked frame | 22 GiB/s |
| client: cursor update in a 100-person room | 40 ns |
| piano bank generation (88 keys, 48 kHz) | 81 ms on 16 threads (1.05 s on 1), 30 MiB |
| synth, 256 voices | 133 µs per 5.3 ms block: 2.5% of one core |
| synth, 1024 voices | 484 µs per block: 9.1% of one core |
| synth, 10k note-ons/s storm | 4.3% DSP, voice stealing bounded at 448 voices |

### SoundFont playback (`./build/mpp_bench sf2 FILE`)

Sampled voices resample with linear interpolation, loop, and run the SF2 volume envelope per sample.

| benchmark | result |
| --- | --- |
| load MPPClassic.sf2 (1.7 MiB, 40 zones) | 0.7 ms |
| load Arachno.sf2 (148 MiB, 138 presets, 4420 zones) | 47 ms (warm cache) |
| load Live HQ Natural GM 2 (798 MiB, 186 presets, 10566 zones) | 102 ms (warm cache); peak RSS ≈ sample data, files are streamed |
| A4 pitch, MPPClassic | 441.4 Hz by autocorrelation (the piano's sharp partials bias it slightly) |
| 128 voices | 135 µs per 5.3 ms block: 2.5% of one core |
| 1024 voices | 770 µs per block: 14.4% of one core |

## Soak (120 s, 200 bots, 8k note-ons/s, 20 chat/s, 20 joins+leaves/s, 20 renames/s)

591k messages processed. Frame p99 was 2.1 ms (GPU), with one frame over 16.7 ms in 120 s.
Anonymous memory every 10 s:
82.1 → 83.1 → 83.8 → 84.5 → 84.7 → 84.8 → 84.9 → 86.1 → 86.2 → 86.3 → 86.4 MiB.
The growth flattens as the text cache approaches its eviction threshold (1500 entries).
Chat history (500 lines), the visual note queue and the synth's event heap are all bounded.

## Correctness under stress

- **Unit tests**: 20 cases, about 2.1M assertions (protocol examples from the official docs, framing
  round trips at every size and chunking, client state, quota semantics, SPSC queue, synth).
- **AddressSanitizer + UBSan**: unit tests, headless client under load, and the full app under load
  (151 participants, 480k note events). No errors. The one suppressed leak is 128 bytes inside libSDL3.
- **ThreadSanitizer**: unit tests and headless client are clean. The full app's reports are all inside
  Mesa (`libgallium`) and libdbus, which TSan cannot see into. None involve vibempp code.
- **libFuzzer** (clang, ASan+UBSan): websocket decoder about 90M executions; JSON parser + client state
  machine about 105M executions after the fix below; SoundFont parser + synth playback about 28M
  executions after its fix. No findings remain.
  - *Found and fixed*: a SoundFont whose `pbag`/`ibag` chunk was shorter than one record made the bag
    count underflow, and the parser read past the chunk (heap overflow). The parser now requires at
    least one record; the crashing input is kept in `tests/corpus/sf2/`.
  - *Found and fixed*: a hostile `nq` message (negative or huge `maxHistLen`) made the note quota resize
    its history to ~2^64 elements, which crashes the client. Every server-supplied number is now
    checked for finiteness and clamped before narrowing. There is a regression test in `unit_tests`.
- **Real server**: a handshake-only probe (`mpp_bench probe wss://backend.multiplayerpiano.net
  https://multiplayerpiano.net`) completes TLS verification and the websocket upgrade, and receives
  MPP.net's `b` challenge. It never sends `hi`, so no session or participant is created.
