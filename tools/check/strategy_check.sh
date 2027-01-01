#!/bin/sh
# The checks of apps/ofm_strategy's live model (config/markets.json's parameters) on a generated market (--synthetic):
#   look-ahead   a run on the market without its last 120 days makes the same orders on every day both have
#   back ends    every back end gives the same report, orders, trades and trace
#   costs        the backtest is after costs; the final orders are in order of expected return (after their costs: the
#                behaviour's calibrated forecast), each with its costs and its chance to fill
#                and still expected to gain after them, each with a stop (held over the night: never unprotected)
#   the funnel   fewer share-days learnt and simulated than the market has, and with the buy rule (sure) the same: no
#                order changes with later data, and it turns shares away
#   exchanges    a market of two exchanges, most shares on one closed on the last day: its shares are still there to buy
#   size         its number of orders learnt (--money): every evening's within the most one may be (--capital), some evenings several
#   lead         every run with a lead market's moves (--lead), twice the market's own mean gap to its next open: the
#                gap's beta on it learnt as 0.5, the orders set from the open it implies (the look-ahead and back end
#                checks with them)
# usage: sh tools/check/strategy_check.sh build/ofm_strategy
set -eu
BIN=${1:-build/ofm_strategy}
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
"$BIN" --synthetic "$W/full.csv"
cut=$(tail -n +2 "$W/full.csv" | cut -d, -f1 | sort -u | tail -n 120 | head -n 1)
awk -F, -v c="$cut" 'NR == 1 || $1 < c' "$W/full.csv" > "$W/cut.csv"
# a lead market's moves (ofm_scan lead's file), one a session on the market's own dates: twice the shares' mean log gap
# from that close to the next day's open (strat::leadRefs' gap: the market's next day only, each under 20%, a stale open
# left out), so its beta is 0.5
tail -n +2 "$W/full.csv" | cut -d, -f1 | sort -u | awk '{ print $1 "," NR }' > "$W/days.csv"
{ echo "date,move"; sort -t, -k2,2 -k1,1 "$W/full.csv" | awk -F, 'NR == FNR { ix[$1] = $2; next } $1 != "date" {
    if ($2 == tk && ix[$1] == ix[pd] + 1 && pc > 0 && $3 > 0 && $3 != pc) { g = log($3 / pc); if (g < 0.2 && g > -0.2) { s[pd] += g; n[pd]++ } }
    tk = $2; pc = $6; pd = $1
  } END { for (x in ix) printf "%s,%.10f\n", x, (n[x] >= 30 ? 2 * s[x] / n[x] : 0) }' "$W/days.csv" - | sort; } > "$W/lead.csv"
backs=$("$BIN" --list | awk '/^back ends:/ { s = 1; next } s { print $1 }')
# the live parameters (the traded value floor scaled to the generated market)
LIVE="--param stopslip=0.1 --param staleopen=1 --param mcnnstep=5 --param mcesl=0.1 --param minvalue=1000 --param hold=2 --lead $W/lead.csv"
# every run at once (each back end's, and the shorter market's): the checks take the longest run's time, not their sum
pids=""
for b in $backs; do
  OFM_LEARN_CACHE="$W/learnt-$b" X_TRADELOG="$W/$b.log" "$BIN" --csv "$W/full.csv" --costs US --backend "$b" $LIVE --json "$W/$b.json" --orders "$W/$b.orders" --trace "$W/$b.tr" --levels "$W/$b.levels" > "$W/$b.out" &
  pids="$pids $!"
done
OFM_LEARN_CACHE="$W/learnt-cut" "$BIN" --csv "$W/cut.csv" --costs US $LIVE --trace "$W/cut.tr" > /dev/null &
pids="$pids $!"
# most shares on an exchange closed on the last day, the others trading (its last 400 days: a year to learn from)
tail -n 400 "$W/days.csv" | awk -F, -v OFS=, 'NR == FNR { day[$1]; last = $1; next } FNR == 1 { print; next } { $2 = ($2 ~ /0$/ ? "A:" : "B:") $2 } ($1 in day) && !($1 == last && $2 ~ /^B:/)' - "$W/full.csv" > "$W/two.csv"
"$BIN" --csv "$W/two.csv" --costs US --backend serial $LIVE --orders "$W/two.json" > /dev/null &
pids="$pids $!"
"$BIN" --csv "$W/two.csv" --costs US --backend serial $LIVE --money 20000 --capital 1000 --books "$W/size" > /dev/null &
pids="$pids $!"
for p in $pids; do wait "$p" || { echo "FAIL: a run of the checks failed"; exit 1; }; done
# with the buy rule, on the trades each market's own run learnt
mv "$W/learnt-$b" "$W/learnt-full"
pids=""
for m in full cut; do
  OFM_LEARN_CACHE="$W/learnt-$m" "$BIN" --csv "$W/$m.csv" --costs US $LIVE --param sure=1 --trace "$W/$m.sure" > "$W/$m.sout" &
  pids="$pids $!"
done
for p in $pids; do wait "$p" || { echo "FAIL: a run with the buy rule failed"; exit 1; }; done
first=""
for b in $backs; do
  sed 's/"backend":"[a-z]*"//' "$W/$b.json" > "$W/$b.cmp"
  if [ -z "$first" ]; then first=$b; continue; fi
  for x in cmp tr orders log levels; do
    cmp -s "$W/$first.$x" "$W/$b.$x" || { echo "FAIL: the back ends $first and $b differ ($x)"; exit 1; }
  done
done
n=$(wc -l < "$W/cut.tr")
[ "$n" -gt 10 ] || { echo "FAIL: only $n orders on the shorter market"; exit 1; }
head -n "$n" "$W/$first.tr" | cmp -s - "$W/cut.tr" || { echo "FAIL: an order changed with later data (look-ahead)"; exit 1; }
ns=$(wc -l < "$W/cut.sure")
{ [ "$ns" -gt 0 ] && [ "$ns" -lt "$n" ] && grep -q "the buy rule: [1-9]" "$W/full.sout"; } || { echo "FAIL: the buy rule: $ns orders against $n without it"; exit 1; }
awk '/the funnel:/ { ok = $4 >= $10 && $10 > $12 && $12 > 0 } END { exit !ok }' "$W/full.sout" || { grep "the funnel:" "$W/full.sout"; echo "FAIL: the funnel: no share dropped before its trades are learnt"; exit 1; }
head -n "$ns" "$W/full.sure" | cmp -s - "$W/cut.sure" || { echo "FAIL: with the buy rule an order changed with later data (look-ahead)"; exit 1; }
grep -q "held up to 2 sessions" "$W/$first.out" || { cat "$W/$first.out"; echo "FAIL: the held book did not run"; exit 1; }
grep -q "the market's open moved 0.500 times the lead's move" "$W/$first.out" || { grep "lead:" "$W/$first.out"; echo "FAIL: the lead's beta not learnt (0.5)"; exit 1; }
jq -e '.lead.beta > 0.4999 and .lead.beta < 0.5001 and .lead.after == .asOf' "$W/$first.orders" > /dev/null || { jq -c .lead "$W/$first.orders"; echo "FAIL: the orders file's lead"; exit 1; }
jq -e '.costs.net == true and .costs.atEnd == true
       and ([.orders[] | .expected] as $e | $e == ($e | sort | reverse))
       and all(.orders[]; .cost > 0 and .expected > 0 and .fill > 0 and .fill <= 1
                          and ((.ifFilled * .fill - .expected) | fabs) < 1e-4 * .expected)' "$W/$first.json" > /dev/null \
  || { echo "FAIL: the final orders are not in order of expected return, or a cost or fill is off"; jq -c '.orders[] | {ticker, gross, cost, fill, expected, ifFilled}' "$W/$first.json"; exit 1; }
jq -e 'all(.orders[]; .bracketStop != null and .bracketStop > 0)' "$W/$first.orders" > /dev/null \
  || { echo "FAIL: an order without a stop"; jq -c '.orders[] | {ticker, bracketTake, bracketStop}' "$W/$first.orders"; exit 1; }
# the watchlist (the 5-minute checks' buys beyond the book): each with a stop, expected to gain after its costs, best
# first, none of the book's own orders
jq -e '([.orders[].ticker]) as $o | all(.watch[]; .bracketStop != null and .bracketStop > 0 and .expected > 0 and .cost > 0 and (.ticker as $t | $o | index($t) | not))
       and ([.watch[] | .expected] as $e | $e == ($e | sort | reverse))' "$W/$first.orders" > /dev/null \
  || { echo "FAIL: the watchlist: an entry without a stop or an expected gain, out of order, or one of the orders"; jq -c '.watch[] | {ticker, expected, bracketStop}' "$W/$first.orders"; exit 1; }
jq -e 'any(.orders[]; .ticker | startswith("B:"))' "$W/two.json" > /dev/null || { jq -c "[.orders[].ticker]" "$W/two.json"; echo "FAIL: the shares of an exchange closed on the last day are not there to buy"; exit 1; }
jq -es 'all(.[].orders[]; .capital <= 1000 and .maxCapital <= 1000) and any(.[]; .orders | length > 1)' "$W"/size/*.json > /dev/null || { echo "FAIL: an order over the most one may be, or never more than one an evening"; exit 1; }
# the desk's learnt brackets day by day: every order's, each day's take-profit over its buy and its stop under it
jq -e --slurpfile o "$W/$first.orders" '([$o[0].orders[].ticker] - keys) == [] and all(.[][]; (.[2] == null or .[3] == null or .[1] == null) or (.[2] > .[1] and .[3] < .[1]))' "$W/$first.levels" > /dev/null \
  || { echo "FAIL: the learnt brackets: an order without its days, or a take-profit under its buy or a stop over it"; exit 1; }
# the 5-minute rescan: a share held is judged by holding it from now (never a buy): kept while that is expected to
# gain, keeping the bracket it was bought with (none written) and its sessions left at most; the rest are buys as in the book
jq -r '.orders[].ticker' "$W/$first.orders" > "$W/rescan.txt"
held=$(head -n 3 "$W/rescan.txt"); tail -n +4 "$W/rescan.txt" > "$W/rescan.tmp"
for t in $held; do echo "$t 2"; done >> "$W/rescan.tmp"; mv "$W/rescan.tmp" "$W/rescan.txt"
"$BIN" --csv "$W/full.csv" --costs US $LIVE --rescan "$W/rescan.txt" --orders "$W/rescan.json" > /dev/null || { echo "FAIL: the rescan did not run"; exit 1; }
jq -e --arg h "$(echo $held)" '($h | split(" ")) as $held
       | all(.orders[]; (.ticker as $t | $held | index($t)) as $i | if $i then .held == true and .bracketStop == null and .bracketTake == null and .expected > 0 and .days <= 2 and .limit == null else .held != true end)
       and ([.orders[] | select(.held == true)] | length) > 0' "$W/rescan.json" > /dev/null \
  || { echo "FAIL: the rescan's held shares: one bought, kept with a new bracket or without a gain, or none kept"; jq -c '.orders[] | {ticker, held, limit, bracketStop, expected, days}' "$W/rescan.json"; exit 1; }
# the checks' learning kept a session a file (OFM_CHECKS_CACHE, the scan's replays from night to night): the same check
# run again reads every trade back and makes the same orders
for r in 1 2; do
  OFM_LEARN_CACHE="$W/lc" OFM_CHECKS_CACHE="$W/cc" "$BIN" --csv "$W/full.csv" --costs US $LIVE --rescan "$W/rescan.txt" --orders "$W/cc$r.json" > "$W/cc$r.out" || { echo "FAIL: the rescan with its learning kept did not run"; exit 1; }
done
{ grep -q "learning: [1-9][0-9]* read back from the learn cache, 0 learnt" "$W/cc2.out" && cmp -s "$W/cc1.json" "$W/cc2.json" && cmp -s "$W/rescan.json" "$W/cc1.json"; } \
  || { echo "FAIL: the checks' learning kept: not read back, or other orders"; grep -h "learning" "$W/cc1.out" "$W/cc2.out"; exit 1; }
# the checks' learners kept from session to session (OFM_ACTORS, a replay's): seven sessions on, their sums read back and
# extended make the same orders as learnt from scratch
mkdir -p "$W/actors"
last=$(tail -n +2 "$W/full.csv" | cut -d, -f1 | sort -u | tail -n 8 | head -n 1)
{ head -n 1 "$W/full.csv"; tail -n +2 "$W/full.csv" | awk -F, -v d="$last" '$1 <= d'; } > "$W/before.csv"
for c in before full; do
  OFM_LEARN_CACHE="$W/lc" OFM_ACTORS="$W/actors" "$BIN" --csv "$W/$c.csv" --costs US $LIVE --rescan "$W/rescan.txt" --orders "$W/act-$c.json" > "$W/act-$c.out" || { echo "FAIL: the rescan with its actors did not run"; exit 1; }
done
{ grep -q "actors: 0 read back, [1-9]" "$W/act-before.out" && grep -q "actors: [1-9][0-9]* read back, [1-9]" "$W/act-full.out" && cmp -s "$W/rescan.json" "$W/act-full.json"; } \
  || { echo "FAIL: the checks' actors: not read back, or other orders"; grep -h "actors" "$W/act-before.out" "$W/act-full.out"; exit 1; }
# every held share's level (the other books' positions keep their limits at them) has a learnt stop, at most 5 daily
# volatilities under the price now
jq -e '(.levels | length) > 0 and all(.levels[]; .stopLearnt and .stop > 0 and (1 - .stop / .close) / .sigma <= 5 + 1e-9)' "$W/rescan.json" > /dev/null \
  || { echo "FAIL: a held share's level without a learnt stop, or one over 5 daily volatilities under its price"; jq -c '.levels[] | {ticker, close, sigma, stop}' "$W/rescan.json"; exit 1; }
# and with every share falling 1% a day, no bracket expected to gain: each position's is still learnt (the least costly);
# a setting of the last scan's the engine has since dropped does not stop a check
awk -F, -v OFS=, 'NR == 1 { print; next } !($1 in n) { n[$1] = ++k } { f = exp(-0.01 * n[$1]); for (j = 3; j <= 6; j++) $j = sprintf("%.6f", $j * f); print }' "$W/full.csv" > "$W/falls.csv"
tail -n +2 "$W/full.csv" | cut -d, -f2 | sort -u | sed 's/$/ 2/' > "$W/held.txt"
"$BIN" --csv "$W/falls.csv" --costs US $LIVE --param minvalue=1 --param recovery=1 --param dropped=1 --rescan "$W/held.txt" --orders "$W/falls.json" > /dev/null || { echo "FAIL: the rescan of falling shares did not run"; exit 1; }
jq -e '(.levels | length) > 0 and all(.levels[]; .stopLearnt and .stop > 0)' "$W/falls.json" > /dev/null || { echo "FAIL: a falling position left without a learnt bracket"; jq -c '.levels[]' "$W/falls.json"; exit 1; }
echo "model: $n orders unchanged by later data; the same on every back end ($(echo $backs | tr ' ' ',')); costs at the end, the final orders by expected return, each with a stop; the watchlist ($(jq '.watch | length' "$W/$first.orders") shares) each with a stop and a gain after costs, none of the orders; the rescan holds $(jq '[.orders[] | select(.held == true)] | length' "$W/rescan.json") of 3 held shares on from now"
