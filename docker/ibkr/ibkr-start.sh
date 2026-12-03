#!/bin/bash
# One container (docker/ibkr/Dockerfile.ibkr): IB Gateway, logged in by IBC (the image's own run.sh), and the bridge
# (/app/bridge/ofm_bridge, C++: the automatic day, the PSAR book, IBKR's bars into the store, its endpoints on a Unix
# socket, /data/history/bridge.sock: no network port).
# Each is started again when it stops: IB Gateway when IBC exits (its nightly restart, a failed login, or a restart IBC
# did not do itself), the bridge when it exits. docker stop ends them all.
set -u

# Started as root only to hand the mounted folders to the image's user (1000), which runs everything else.
if [ "$(id -u)" = 0 ]; then
  chown -R 1000:1000 /data/history 2>/dev/null || true
  [ -d /data/eodgit ] && chown -R 1000:1000 /data/eodgit 2>/dev/null
  exec setpriv --reuid=1000 --regid=1000 --init-groups env HOME=/home/ibgateway USER=ibgateway "$0" "$@"
fi

stop_all() {
  echo "ibkr-start: stopping"
  kill "$GATEWAY_LOOP" "$BRIDGE_LOOP" "$LIVE_LOOP" 2>/dev/null
  pkill -TERM -f ibcalpha.ibc 2>/dev/null
  pkill -TERM -x ofm_bridge 2>/dev/null
  wait
  exit 0
}
trap stop_all TERM INT

(
  while true; do
    "${SCRIPT_PATH:-/home/ibgateway/scripts}/run.sh"
    echo "ibkr-start: IB Gateway stopped (exit $?); starting it again in 10 seconds"
    # run.sh starts its display, VNC and port forwarding afresh: the old ones go first
    pkill x11vnc 2>/dev/null; pkill Xvfb 2>/dev/null; pkill -f run_socat.sh 2>/dev/null; pkill socat 2>/dev/null
    sleep 10
  done
) &
GATEWAY_LOOP=$!

# The bridge reaches IB Gateway inside the container: its own API port (paper 4002, live 4001).
if [ -z "${IB_PORT:-}" ]; then
  if [ "${TRADING_MODE:-paper}" = live ]; then IB_PORT=4001; else IB_PORT=4002; fi
fi
export IB_PORT

# The bridge: its endpoints on the socket beside its history (the runner mounts the folder; mode 600); its working
# copies of the store's files in a folder of its own (not /tmp, where another user's folder would stop its writes).
export BRIDGE_SOCKET=${BRIDGE_SOCKET:-${HISTORY_DIR:-/data/history}/bridge.sock}
export ORDERS_DIR=${ORDERS_DIR:-$HOME/ofm-orders}
mkdir -p "$ORDERS_DIR"
(
  cd /app || exit 1
  while true; do
    /app/bridge/ofm_bridge
    echo "ibkr-start: the bridge stopped (exit $?); starting it again in 5 seconds"
    sleep 5
  done
) &
BRIDGE_LOOP=$!

# Liveness: a bridge whose process runs but no longer answers, or whose scheduler, watchdog or background reads
# stopped turning (GET /live answers 503), is ended after 3 failed checks a minute apart; the loop above starts it
# again. Its steps are marked done in the history, so the new one catches up and never repeats a step.
(
  url=http://bridge/live
  sleep 180
  fails=0
  while true; do
    if curl -sf --max-time 20 --unix-socket "$BRIDGE_SOCKET" "$url" >/dev/null 2>&1; then fails=0; else fails=$((fails + 1)); fi
    if [ "$fails" -ge 3 ]; then
      echo "ibkr-start: the bridge failed 3 liveness checks ($(curl -s --max-time 10 --unix-socket "$BRIDGE_SOCKET" "$url" 2>&1 | head -c 200)); restarting it"
      pkill -TERM -x ofm_bridge 2>/dev/null; sleep 20; pkill -KILL -x ofm_bridge 2>/dev/null
      fails=0
      sleep 120
    fi
    sleep 60
  done
) &
LIVE_LOOP=$!

wait
