#!/bin/sh
# Latency (each round) and throughput (the median of the rounds) on this machine. It needs h2load, and node for the comparison.
# The machine must be idle: other programs can change the results more than 2 times.
# usage: samples/benchmark.sh BUILD_DIR [ROUNDS]
BUILD=${1:?usage: $0 BUILD_DIR [ROUNDS]}
ROUNDS=${2:-5}
SAMPLES=$(dirname "$0")
CERT=$SAMPLES/../test/fixtures/cert.pem
KEY=$SAMPLES/../test/fixtures/key.pem
RESULTS=$(mktemp)
PID=
trap 'kill $PID 2>/dev/null; rm -f "$RESULTS"' EXIT

stop() {
  kill $PID
  wait $PID 2>/dev/null
}

# name, h2load arguments
throughput() {
  name=$1
  shift
  output=$(h2load "$@" 2>&1)
  echo "$output" | grep -q ' 0 failed, 0 errored, 0 timeout' || { echo "$output" >&2; exit 1; }
  echo "$name	$(echo "$output" | grep -oE '[0-9.]+ req/s' | head -1 | cut -d' ' -f1)" >> "$RESULTS"
}

uptime
echo "Latency, one request at a time:"
THREADS=1 "$BUILD/webserver" "$CERT" "$KEY" > /dev/null &
PID=$!
sleep 1
round=0
while [ $round -lt "$ROUNDS" ]; do
  round=$((round + 1))
  "$BUILD/benchmark" "$CERT" || exit 1
done
stop

round=0
while [ $round -lt "$ROUNDS" ]; do
  round=$((round + 1))
  for threads in 1 4 8; do
    THREADS=$threads "$BUILD/webserver" "$CERT" "$KEY" > /dev/null &
    PID=$!
    sleep 1
    throughput "HTTP/1.1, $threads loops" --h1 -t4 -c64 -n300000 http://127.0.0.1:8080/plain
    throughput "HTTP/2 TLS, $threads loops" -t4 -c64 -m10 -n400000 https://127.0.0.1:8443/plain
    stop
  done
  if command -v node > /dev/null; then
    node "$SAMPLES/benchmark_node.js" "$CERT" "$KEY" &
    PID=$!
    sleep 1
    throughput "HTTP/1.1, node.js" --h1 -t4 -c64 -n100000 http://127.0.0.1:8081/plain
    throughput "HTTP/2 TLS, node.js" -t4 -c64 -m10 -n100000 https://127.0.0.1:8444/plain
    stop
  fi
done
echo "Requests per second, 64 connections (median, lowest, highest):"
sort -t "	" -k1,1 -k2,2n "$RESULTS" | awk -F '\t' '
  function show() { if (n) printf "%-24s %9d %9d %9d\n", name, v[int((n + 1) / 2)], v[1], v[n] }
  $1 != name { show(); name = $1; n = 0 }
  { v[++n] = $2 }
  END { show() }'
uptime
