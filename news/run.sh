#!/bin/sh
# The news test, start to end: the stored headlines read by Synaptic's reader, then judged on the stored prices.
#   news/run.sh EOD INTRADAY OUT    with SYNAPTIC: the folder with the built synaptic, include/, libsynaptic.a and grammar/
set -e
root=$(cd "$(dirname "$0")/.." && pwd); eod=$1 intraday=$2 out=$3
[ -n "$out" ] && [ -x "$SYNAPTIC/synaptic" ] || { sed -n '2,3p' "$0"; exit 2; }
mkdir -p "$out"
for p in read replay comment; do "$SYNAPTIC/synaptic" build "$root/news/$p.synaptic" --runtime "$SYNAPTIC" -o "$out/$p" & done; wait
"$out/read" "$eod" "$SYNAPTIC/grammar" "$out"
for w in 5 30; do
  "$out/replay" news "$out/said.csv" "$eod" "$intraday" "$w" > "$out/news-$w.txt" 2>&1 &
  "$out/replay" targets "$out/targets.csv" "$eod" "$intraday" "$w" > "$out/targets-$w.txt" 2>&1 &
done; wait
"$out/comment" judge "$eod" "$out/said.csv" > "$out/comments.txt" 2>&1 || true
cat "$out/news-5.txt" "$out/news-30.txt" "$out/targets-5.txt" "$out/targets-30.txt" "$out/comments.txt"
