#!/bin/sh
# The bridge end to end (apps/ofm_bridge): the real program on a stand-in store (a bare repository with the UK's
# orders, served as file://, read and written through libgit2), its clock set to a weekday at 16:45 London (the day's
# report due), IB Gateway absent. Checked through its endpoints on its Unix socket, as the gateway workflow calls them:
#   the socket only the bridge's user's (mode 600), and no network port;
#   /live and /status answer without the key, the others only with it;
#   the watchdog finds IB Gateway down (its API silent), and /diag says so;
#   the report is tried at its time and fails visibly (no gateway), in /status's last actions;
#   a dry-run placing lists the store's orders (read through the clone);
#   POST /intraday is taken in the background; a bad market is refused;
#   the bridge's state reaches the store (the mirror's upload: a commit through libgit2);
#   split in two (as the container runs it): the trading bridge and the data bridge, each on its own socket, each
#   taking only its own requests (bars, 5-minute bars, spreads and news the data bridge's; the steps the trading bridge's).
#   tests/bridge/e2e.sh BUILD_DIR
set -eu
B=$1
W=$(mktemp -d)
trap 'kill $PID ${TPID:-} ${DPID:-} 2>/dev/null || true; rm -rf "$W"' EXIT
"$B/eod_git_check" --seed "$W"
cat > "$W/UK.json" <<'EOF'
{"model":"m","book":"hold","asOf":"2026-12-01","days":5,"slots":5,"orders":[{"ticker":"AAA","quantity":10,"limit":350,"entry":"open","close":350}],"candidates":[]}
EOF
printf 'orders/UK.json\t%s\n' "$W/UK.json" | "$B/eod_git" --dir "$W/seed.git" --url "file://$W/origin.git" put --message "orders" > /dev/null
mkdir -p "$W/h" "$W/c"
HISTORY_DIR="$W/h" ORDERS_DIR="$W/c" EOD_URL="file://$W/origin.git" EOD_CLONE="$W/clone/eod.git" EOD_TOKEN=stand-in EOD_FRESH=0 \
  AUTO_MARKETS=UK BRIDGE_KEY=k BRIDGE_VERSION=e2e IB_PORT=4999 IBC_COMMAND_PORT=4998 \
  BRIDGE_CLOCK=20261202-16:45:30 "$B/ofm_bridge" > "$W/log" 2>&1 &
PID=$!
fail=0
ok() { echo "$1: OK"; }
bad() { echo "$1: FAILED"; fail=1; }
S="$W/h/bridge.sock"
c() { curl -s --unix-socket "$S" "$@"; }
get() { c -H "X-Bridge-Key: k" "http://bridge$1"; }
post() { c -H "X-Bridge-Key: k" -H 'Content-Type: application/json' "http://bridge$1" -d "$2"; }
code() { c -o /dev/null -w '%{http_code}' "$@"; }
# until: the condition (a command), the seconds to wait
until_() { n=0; while ! eval "$1" > /dev/null 2>&1; do n=$((n + 1)); [ $n -gt "$2" ] && return 1; sleep 1; done; }

until_ "c -f http://bridge/live" 20 && ok "the bridge answers /live on its socket" || bad "the bridge answers /live on its socket"
[ "$(stat -c %a "$S")" = 600 ] && ok "the socket only the bridge's user's (mode 600)" || bad "the socket's mode ($(stat -c %a "$S"))"
# no network port: none of the bridge's sockets is a listening TCP one (/proc: its file descriptors' socket inodes
# against the listening entries, state 0A, of /proc/net/tcp and tcp6)
inodes=$(ls -l /proc/$PID/fd 2>/dev/null | sed -n 's/.*socket:\[\([0-9]*\)\].*/\1/p' || true)
listening=$(cat /proc/net/tcp /proc/net/tcp6 2>/dev/null | awk '$4 == "0A" {print $10}' || true)
tcp=0
for i in $inodes; do echo "$listening" | grep -qx "$i" && tcp=1; done
[ -n "$inodes" ] && [ $tcp = 0 ] && ok "no network port (its sockets: none listening on TCP)" || bad "no network port"
[ "$(code http://bridge/status)" = 200 ] && ok "/status without the key" || bad "/status without the key"
[ "$(code http://bridge/diag)" = 401 ] && ok "/diag only with the key" || bad "/diag only with the key"
get /version | grep -q '"bridge":"c++"' && ok "/version: the C++ bridge" || bad "/version"
until_ "get /status | grep -q '\"ok\":false,\"fails\"'" 40 && ok "the watchdog: IB Gateway's API silent" || bad "the watchdog: IB Gateway's API silent"
get /diag | grep -q 'API does not answer' && ok "/diag: the watchdog's finding" || bad "/diag: the watchdog's finding"
until_ "get /status | grep -q '\"action\":\"report\",\"ok\":false'" 90 && ok "the report tried at 16:45, failing visibly (no gateway)" || bad "the report tried at 16:45"
grep -q '"action":"report"' "$W/h/actions-all.json" 2>/dev/null && ok "its last actions kept in its history (a restart keeps them)" || bad "its last actions kept in its history"
post /place '{"market":"UK","dryRun":true}' | grep -Eq 'AAA: buy [0-9]+ at 350' && ok "a dry-run placing: the store's orders (through the clone)" || bad "a dry-run placing"
[ "$(code -H 'X-Bridge-Key: k' http://bridge/intraday -d '{"market":"UK","days":1,"tickers":["AAA"]}')" = 202 ] && ok "POST /intraday: taken in the background" || bad "POST /intraday"
[ "$(code -H 'X-Bridge-Key: k' http://bridge/bars -d '{"market":"US","markets":["US"],"daily":true,"tickers":["NASDAQ:QQQ"]}')" = 202 ] && ok "POST /bars: named shares taken in the background" || bad "POST /bars (named)"
[ "$(code -H 'X-Bridge-Key: k' http://bridge/news -d '{"market":"US","days":30,"tickers":["AAA"]}')" = 202 ] && ok "POST /news: taken in the background" || bad "POST /news"
[ "$(code -H 'X-Bridge-Key: k' http://bridge/place -d '{"market":"XX"}')" = 400 ] && ok "a bad market refused" || bad "a bad market refused"
until_ "\"$B/eod_git\" --dir \"$W/check.git\" --url \"file://$W/origin.git\" --fresh 0 get bridge/state.json | grep -q files" 90 &&
  ok "the bridge's state in the store (the mirror's commit through libgit2)" || bad "the bridge's state in the store"
# the two bridges of the container: a trading and a data bridge, side by side on one history and its shared folder
mkdir -p "$W/h2/shared" "$W/c2"
for role in trade data; do
  sock="$W/h2/bridge.sock"; [ $role = data ] && sock="$W/h2/data.sock"
  HISTORY_DIR="$W/h2" ORDERS_DIR="$W/c2" EOD_URL="file://$W/origin.git" EOD_CLONE="$W/clone2/eod.git" EOD_TOKEN=stand-in EOD_FRESH=0 \
    AUTO_MARKETS=UK BRIDGE_KEY=k BRIDGE_VERSION=e2e IB_PORT=4999 IBC_COMMAND_PORT=4998 BRIDGE_SHARED="$W/h2/shared" BRIDGE_SOCKET="$sock" \
    BRIDGE_CLOCK=20261202-16:45:30 "$B/ofm_bridge" $role > "$W/log-$role" 2>&1 &
  [ $role = trade ] && TPID=$! || DPID=$!
done
T="$W/h2/bridge.sock" D="$W/h2/data.sock"
code2() { s=$1; shift; curl -s --unix-socket "$s" -o /dev/null -w '%{http_code}' -H "X-Bridge-Key: k" -H 'Content-Type: application/json' "$@"; }
until_ "curl -sf --unix-socket \"$T\" http://bridge/live && curl -sf --unix-socket \"$D\" http://bridge/live" 20 &&
  ok "split: the trading and the data bridge each answer /live on their own socket" || bad "split: both bridges answer /live"
[ "$(code2 "$D" http://bridge/intraday -d '{"market":"UK","days":1,"tickers":["AAA"]}')" = 202 ] && [ "$(code2 "$D" http://bridge/place -d '{"market":"UK","dryRun":true}')" = 404 ] &&
  ok "split: the data bridge takes the 5-minute bars, not a placing" || bad "split: the data bridge's requests"
[ "$(code2 "$D" http://bridge/news -d '{"market":"US","days":30,"tickers":["AAA"]}')" = 202 ] && [ "$(code2 "$T" http://bridge/news -d '{"market":"US","days":30,"tickers":["AAA"]}')" = 409 ] &&
  ok "the news: the data bridge's, not the trading bridge's" || bad "the news request's bridge"
[ "$(code2 "$T" http://bridge/intraday -d '{"market":"UK","days":1,"tickers":["AAA"]}')" = 409 ] && curl -s --unix-socket "$T" -H "X-Bridge-Key: k" http://bridge/place -d '{"market":"UK","dryRun":true}' | grep -Eq 'AAA: buy [0-9]+ at 350' &&
  ok "split: the trading bridge places, and sends the 5-minute bars to the data bridge" || bad "split: the trading bridge's requests"
grep -q 'the data bridge' "$W/log-data" && grep -q 'the trade bridge' "$W/log-trade" && ok "split: each says its role" || bad "split: each says its role"
if [ $fail -ne 0 ]; then echo "the bridge's log:"; tail -30 "$W/log"; for r in trade data; do echo "the $r bridge's log:"; tail -15 "$W/log-$r" 2>/dev/null; done; fi
exit $fail
