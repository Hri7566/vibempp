#!/usr/bin/env bash
# Network load sweep: headless MppClient vs mock_server at escalating loads.
# usage: tests/net_sweep.sh [build-dir] [seconds] [update-hz]
set -euo pipefail
B=${1:-build}; SECS=${2:-8}; HZ=${3:-60}
PORT=8790
#        name        bots cursor_hz nps     chat churn rename batch
LOADS=( "normal      30   20        500     1    0.2   0.2    no"
        "busy        100  20        5000    5    1     1      no"
        "black-midi  100  20        50000   5    1     1      no"
        "huge-room   500  30        20000   20   10    10     no"
        "extreme     500  60        200000  50   20    20     no"
        "extreme-b   500  60        200000  50   20    20     yes" )
for L in "${LOADS[@]}"; do
  read -r name bots hz nps chat churn rename batch <<<"$L"
  PORT=$((PORT+1))
  extra=""; [[ $batch == yes ]] && extra="--batch"
  "$B/mock_server" --port $PORT --bots $bots --cursor-hz $hz --nps $nps --chat-ps $chat \
      --churn-ps $churn --rename-ps $rename --duration $((SECS+3)) --quiet $extra 2>/tmp/vibempp_sweep_srv.$$ &
  srv=$!
  for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break; sleep 0.05; done
  res=$("$B/mpp_bench" net ws://127.0.0.1:$PORT "$SECS" "$HZ")
  wait $srv || true
  printf '%-11s %s\n' "$name" "$res"
  grep FINAL /tmp/vibempp_sweep_srv.$$ | sed 's/^/            server: /'
  rm -f /tmp/vibempp_sweep_srv.$$
done
