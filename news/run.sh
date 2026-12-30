#!/bin/sh
# The news test, start to end: the stored headlines read by svr-net/meaning, then judged on the stored prices.
#   news/run.sh EOD INTRADAY OUT    with CONFORMA (its folder) and svr-net/meaning checked out as .meaning in this repository
set -e
root=$(cd "$(dirname "$0")/.." && pwd); eod=$1 intraday=$2 out=$3
[ -n "$out" ] && [ -x "$CONFORMA/conforma" ] && [ -d "$root/.meaning" ] || { sed -n '2,3p' "$0"; exit 2; }
mkdir -p "$out"; cp "$CONFORMA/grammar/en.grammar" "$root/.meaning/grammar/en.words" "$out/"
for p in read replay comment; do "$CONFORMA/conforma" build "$root/news/$p.conforma" --runtime "$CONFORMA" -o "$out/$p" & done; wait
"$out/read" "$eod" "$out" "$out"
for w in 5 30; do
  "$out/replay" news "$out/said.csv" "$eod" "$intraday" "$w" > "$out/news-$w.txt" 2>&1 &
  "$out/replay" targets "$out/targets.csv" "$eod" "$intraday" "$w" > "$out/targets-$w.txt" 2>&1 &
done; wait
"$out/comment" judge "$eod" "$out/said.csv" > "$out/comments.txt" 2>&1 || true
cat "$out/news-5.txt" "$out/news-30.txt" "$out/targets-5.txt" "$out/targets-30.txt" "$out/comments.txt"
