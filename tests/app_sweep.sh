#!/usr/bin/env bash
# Full-app load sweep: vibempp (Xvfb, dummy audio driver) vs mock_server.
# usage: tests/app_sweep.sh [build-dir] [seconds] [extra vibempp args...]
# VIDEO=xvfb (default): Xvfb + llvmpipe software GL (pessimistic, portable)
# VIDEO=offscreen: SDL offscreen driver via EGL -> the real GPU, no window
set -euo pipefail
B=${1:-build}; SECS=${2:-10}; shift 2 || true
PORT=8810
OUT=$(mktemp -d)
LOADS=( "normal      30   20  500     1   0.2  0.2"
        "busy        100  20  5000    5   1    1"
        "black-midi  100  20  50000   5   1    1"
        "huge-room   500  30  20000   20  10   10"
        "extreme     500  60  200000  50  20   20" )
printf '%-11s %6s %7s %7s %7s %7s %6s %8s %9s %7s %6s %7s %7s\n' load fps p50ms p99ms maxms upd99 '>16ms' msgs/s notes/s dsp% voices cpu% anonMB
for L in "${LOADS[@]}"; do
  read -r name bots hz nps chat churn rename <<<"$L"
  PORT=$((PORT+1))
  "$B/mock_server" --port $PORT --bots $bots --cursor-hz $hz --nps $nps --chat-ps $chat \
      --churn-ps $churn --rename-ps $rename --duration $((SECS+6)) --quiet 2>/dev/null &
  srv=$!
  for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break; sleep 0.05; done
  if [[ ${VIDEO:-xvfb} == offscreen ]]; then run=(env SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy)
  else run=(env SDL_VIDEODRIVER=x11 SDL_AUDIO_DRIVER=dummy xvfb-run -a -s "-screen 0 1280x720x24"); fi
  "${run[@]}" "$B/vibempp" --no-config --url ws://127.0.0.1:$PORT --origin "" --room lobby \
    --bench "$SECS" --bench-out "$OUT/$name.json" "$@" >/dev/null 2>&1 || true
  kill $srv 2>/dev/null || true; wait $srv 2>/dev/null || true
  python3 - "$OUT/$name.json" "$name" <<'PY'
import json,sys
r=json.load(open(sys.argv[1]))
print('%-11s %6.1f %7.2f %7.2f %7.2f %7.2f %6d %8.0f %9.0f %7.2f %6d %7.1f %7.1f'%(sys.argv[2],r['fps'],r['frame_ms_p50'],
  r['frame_ms_p99'],r['frame_ms_max'],r['update_ms_p99'],r['frames_over_16_7ms'],r['msgs_per_sec'],r['notes_per_sec'],
  r.get('synth_dsp_load_pct',0),r.get('synth_peak_voices',0),r['cpu_pct_of_one_core'],r['rss_anon_mib']))
PY
done
echo "reports: $OUT"
