#!/bin/bash
# One container (docker/ibkr/Dockerfile.ibkr): IB Gateway, logged in by IBC (the image's own run.sh), and the bridge
# (/app/bridge/ofm_bridge, C++) as two processes: the trading bridge (the automatic day: the steps, the checks, the
# desk's reads; /data/history/bridge.sock) and the data bridge (IBKR's daily and 5-minute bars, the spreads, the
# backfills; /data/history/data.sock), each with its own IBKR connections, so a long fetch never holds a step back;
# Unix sockets only, no network port. Each is started again when it stops: IB Gateway when IBC exits (its nightly
# restart, a failed login, or a restart IBC did not do itself), each bridge when it exits. docker stop ends them all.
set -u

# Started as root only to hand the mounted folders to the image's user (1000), which runs everything else.
if [ "$(id -u)" = 0 ]; then
  chown -R 1000:1000 /data/history 2>/dev/null || true
  [ -d /data/eodgit ] && chown -R 1000:1000 /data/eodgit 2>/dev/null
  exec setpriv --reuid=1000 --regid=1000 --init-groups env HOME=/home/ibgateway USER=ibgateway "$0" "$@"
fi

stop_all() {
  echo "ibkr-start: stopping"
  kill "$GATEWAY_LOOP" "$TRADE_LOOP" "$DATA_LOOP" "$LIVE_LOOP" 2>/dev/null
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

# The bridges: each its endpoints on a socket beside the history (the runner mounts the folder; mode 600); their
# working copies of the store's files in a folder of their own (not /tmp, where another user's folder would stop
# writes); BRIDGE_SHARED the folder where a step's hold on IBKR and a fetch's pause pass between them.
HIST=${HISTORY_DIR:-/data/history}
export ORDERS_DIR=${ORDERS_DIR:-$HOME/ofm-orders}
export BRIDGE_SHARED=${BRIDGE_SHARED:-$HIST/shared}
mkdir -p "$ORDERS_DIR" "$BRIDGE_SHARED"
socketOf() { if [ "$1" = data ]; then echo "$HIST/data.sock"; else echo "$HIST/bridge.sock"; fi; }
bridgeLoop() {  # the role's bridge, started again whenever it exits
  cd /app || exit 1
  while true; do
    if [ -f bridge/version ]; then BRIDGE_VERSION=$(<bridge/version); fi  # a newer bridge swapped in (bridge-gateway.yml)
    BRIDGE_SOCKET=$(socketOf "$1") /app/bridge/ofm_bridge "$1"
    echo "ibkr-start: the $1 bridge stopped (exit $?); starting it again in 5 seconds"
    sleep 5
  done
}
bridgeLoop trade &
TRADE_LOOP=$!
bridgeLoop data &
DATA_LOOP=$!

# Liveness: a bridge whose process runs but no longer answers, or whose loops stopped turning (GET /live answers 503),
# is ended after 3 failed checks a minute apart, the other left running; its loop above starts it again. The steps are
# marked done in the history, so a new trading bridge catches up and never repeats a step; a fetch cut short goes on
# from the months the store holds.
(
  url=http://bridge/live
  sleep 180
  declare -A fails=([trade]=0 [data]=0)
  while true; do
    for role in trade data; do
      if curl -sf --max-time 20 --unix-socket "$(socketOf $role)" "$url" >/dev/null 2>&1; then fails[$role]=0; else fails[$role]=$((fails[$role] + 1)); fi
      if [ "${fails[$role]}" -ge 3 ]; then
        echo "ibkr-start: the $role bridge failed 3 liveness checks ($(curl -s --max-time 10 --unix-socket "$(socketOf $role)" "$url" 2>&1 | head -c 200)); restarting it"
        pkill -TERM -f "ofm_bridge $role" 2>/dev/null; sleep 20; pkill -KILL -f "ofm_bridge $role" 2>/dev/null
        fails[$role]=0
      fi
    done
    sleep 60
  done
) &
LIVE_LOOP=$!

wait
