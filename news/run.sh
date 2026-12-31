#!/bin/sh
# The news tests, start to end: the stored headlines read by Synaptic's reader, then judged on the stored prices.
#   news/run.sh EOD INTRADAY OUT    with SYNAPTIC: the folder with the built synaptic, include/, libsynaptic.a and grammar/
# The sources begin at different times (Briefing's analysts in January 2025, Dow Jones' wires in July 2026), so that "nobody said anything"
# is told apart before and since the wires, and the comments learn from Briefing's headlines alone, then from all of them.
set -e
root=$(cd "$(dirname "$0")/.." && pwd); eod=$1 intraday=$2 out=$3
[ -n "$out" ] && [ -x "$SYNAPTIC/synaptic" ] || { sed -n '2,3p' "$0"; exit 2; }
mkdir -p "$out/briefing/news/US"
for p in read replay comment quiet grammar; do "$SYNAPTIC/synaptic" build "$root/news/$p.synaptic" --runtime "$SYNAPTIC" -o "$out/$p" & done; wait
# A source begins on the first day it has this many lines: a stray one can stand a year before the rest.
first() { cat "$eod"/news/US/*.csv | awk -F, -v of="$1" -v least="$2" '$2 ~ of && ++n[substr($1, 1, 10)] == least { print substr($1, 1, 10) }' | sort | head -1; }
from=$(first '^BRFUPDN$' 1) wires=$(first '^DJ-' 100)
gzip -dc "$eod/research/us-announcements.csv.gz" > "$out/filings.csv"
for f in "$eod"/news/US/*.csv; do awk -F, -v from="$from" '$2 ~ /^BRF/ && $1 >= from' "$f" > "$out/briefing/news/US/${f##*/}"; done
"$out/read" "$eod" "$SYNAPTIC/grammar" "$out" &
"$out/read" "$out/briefing" "$SYNAPTIC/grammar" "$out/briefing" > "$out/briefing/read.txt" & wait
for w in 5 30; do
  "$out/replay" news "$out/said.csv" "$eod" "$intraday" "$w" > "$out/news-$w.txt" 2>&1 &
  "$out/replay" targets "$out/targets.csv" "$eod" "$intraday" "$w" > "$out/targets-$w.txt" 2>&1 &
done; wait
"$out/quiet" judge "$eod" "$out/said.csv" "$out/filings.csv" "${from:-2025-01-01}" "${wires:-2026-07-01}" > "$out/quiet.txt" 2>&1 &
"$out/comment" judge "$eod" "$out/briefing/said.csv" > "$out/comments-briefing.txt" 2>&1 &
"$out/comment" judge "$eod" "$out/said.csv" > "$out/comments.txt" 2>&1 & wait
# the trading grammar, learnt anew each time from all that is stored
mkdir -p "$out/learnt"
{ "$out/grammar" learn "$eod" "$out/learnt" && "$out/grammar" judge "$out/learnt/sentences.csv" "$eod" "$intraday"; } > "$out/grammar.txt" 2>&1
echo "analysts from ${from:-never}, the wires from ${wires:-never}"
for t in news-5 news-30 targets-5 targets-30 quiet comments-briefing comments grammar; do echo "== $t"; cat "$out/$t.txt"; done
