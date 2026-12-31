#!/bin/sh
# The news test, start to end: the stored headlines read by svr-net/synaptic, then judged on the stored prices.
#   news/run.sh EOD INTRADAY OUT    with SYNAPTIC, COMPUTE and STORE: the folders svr-net/synaptic, compute and store are
#                                   checked out in (synaptic is made of the other two)
#   news/run.sh check OUT           the reader built and checked on news/sample.txt alone
set -e
here=$(cd "$(dirname "$0")" && pwd)
for d in "$SYNAPTIC/include/synaptic" "$COMPUTE/qecga" "$STORE/include/synstore"; do [ -d "$d" ] || { sed -n '2,5p' "$0"; exit 2; }; done
[ $# = 3 ] || { [ $# = 2 ] && [ "$1" = check ]; } || { sed -n '2,5p' "$0"; exit 2; }
for out; do :; done
mkdir -p "$out"
cxx="${CXX:-g++} -std=c++20 -O2 -DNDEBUG -pthread"
$cxx -march=x86-64-v3 -isystem "$SYNAPTIC/include" -isystem "$COMPUTE" -isystem "$STORE/include" "$here/read.cpp" -o "$out/read" & reader=$!
if [ "$1" != check ]; then
  $cxx "$here/replay.cpp" -o "$out/replay" & replay=$!
  $cxx "$here/comment.cpp" -o "$out/comment" & comment=$!
  wait $replay; wait $comment
fi
wait $reader
"$out/read" check "$here/sample.txt"
[ "$1" != check ] || exit 0
eod=$1 intraday=$2
"$out/read" "$eod" "$out"
for w in 5 30; do
  "$out/replay" news "$out/said.csv" "$eod" "$intraday" "$w" > "$out/news-$w.txt" 2>&1 &
  "$out/replay" targets "$out/targets.csv" "$eod" "$intraday" "$w" > "$out/targets-$w.txt" 2>&1 &
done; wait
"$out/comment" judge "$eod" "$out/said.csv" > "$out/comments.txt" 2>&1 || true
cat "$out/news-5.txt" "$out/news-30.txt" "$out/targets-5.txt" "$out/targets-30.txt" "$out/comments.txt"
