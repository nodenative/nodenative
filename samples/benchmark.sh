#!/bin/sh
# Latency (each round), throughput and memory (the median of the rounds) on this machine.
# It needs h2load. For the comparison it also runs node.js and the Rust servers hyper and actix-web, when node and
# cargo are installed. The machine must be idle: other programs can change the results more than 2 times.
# usage: samples/benchmark.sh BUILD_DIR [ROUNDS [OUTPUT]]
#   OUTPUT: file for the medians, to compare runs with samples/benchmark_compare.sh OLD NEW
BUILD=${1:?usage: $0 BUILD_DIR [ROUNDS [OUTPUT]]}
ROUNDS=${2:-5}
OUTPUT=$3
SAMPLES=$(dirname "$0")
# The certificate of the tests, which the build makes (ninja -C BUILD_DIR test_certs)
CERT=$BUILD/test-certs/cert.pem
KEY=$BUILD/test-certs/key.pem
[ -f "$CERT" ] || { echo "$CERT: missing, run: ninja -C $BUILD test_certs" >&2; exit 1; }
RUST=$SAMPLES/benchmark_rust/target/release/benchmark_rust
RESULTS=$(mktemp)
SUMMARY=$(mktemp)
PID=
SAMPLER=
trap 'kill $PID $SAMPLER 2>/dev/null; rm -f "$RESULTS" "$RESULTS.peak" "$RESULTS.latency" "$SUMMARY"' EXIT

# Resident memory of the server in MB
rss() {
  ps -o rss= -p "$PID" | awk '{ printf "%.1f", $1 / 1024 }'
}

# name, command...: starts a server, and records its memory when it is ready
start() {
  name=$1
  shift
  "$@" > /dev/null &
  PID=$!
  sleep 1
  echo "$name	idle MB	$(rss)" >> "$RESULTS"
}

stop() {
  kill $PID
  wait $PID 2>/dev/null
}

# name, test, h2load arguments: records requests per second, and the highest memory use during the test
throughput() {
  name=$1
  test=$2
  shift 2
  : > "$RESULTS.peak"
  (while kill -0 "$PID" 2>/dev/null; do rss >> "$RESULTS.peak"; echo >> "$RESULTS.peak"; sleep 0.1; done) &
  SAMPLER=$!
  output=$(h2load "$@" 2>&1)
  kill $SAMPLER 2>/dev/null
  wait $SAMPLER 2>/dev/null
  echo "$output" | grep -q ' 0 failed, 0 errored, 0 timeout' || { echo "$name, $test:" >&2; echo "$output" >&2; exit 1; }
  echo "$name	$test req/s	$(echo "$output" | grep -oE '[0-9.]+ req/s' | head -1 | cut -d' ' -f1)" >> "$RESULTS"
  echo "$name	$test peak MB	$(sort -n "$RESULTS.peak" | tail -1)" >> "$RESULTS"
}

# server, number of threads
threads() {
  if [ "$2" = 1 ]; then echo "$1, 1 thread"; else echo "$1, $2 threads"; fi
}

# name, port for HTTP/1.1, port for HTTP/2 TLS, number of requests, command...
measure() {
  name=$1
  http=$2
  https=$3
  requests=$4
  shift 4
  start "$name" "$@"
  throughput "$name" "HTTP/1.1" --h1 -t4 -c64 -n"$requests" "http://127.0.0.1:$http/plain"
  throughput "$name" "HTTP/2 TLS" -t4 -c64 -m10 -n"$requests" "https://127.0.0.1:$https/plain"
  stop
}

if command -v cargo > /dev/null; then
  # rustup takes the Rust version from rust-toolchain.toml in the current directory
  (cd "$SAMPLES/benchmark_rust" && cargo build --release --quiet) || exit 1
fi

uptime
echo "Latency, one request at a time:"
THREADS=1 "$BUILD/webserver" "$CERT" "$KEY" > /dev/null &
PID=$!
sleep 1
round=0
while [ $round -lt "$ROUNDS" ]; do
  round=$((round + 1))
  "$BUILD/benchmark" "$CERT" > "$RESULTS.latency" || exit 1
  cat "$RESULTS.latency"
  # "HTTP/2 TLS   1387   2131   80   234" -> one value per line
  awk '/^HTTP/ {
    n = split($0, f, / +/); name = f[1]; first = 2
    if (f[2] == "TLS") { name = name " TLS"; first = 3 }
    split("new p50,new p99,reused p50,reused p99", label, ",")
    for (i = 0; i < 4; i++) printf "nodenative latency\t%s %s us\t%s\n", name, label[i + 1], f[first + i]
  }' "$RESULTS.latency" >> "$RESULTS"
done
stop

round=0
while [ $round -lt "$ROUNDS" ]; do
  round=$((round + 1))
  echo "Round $round of $ROUNDS"
  for threads in 1 4 8; do
    measure "$(threads nodenative $threads)" 8080 8443 400000 env THREADS=$threads "$BUILD/webserver" "$CERT" "$KEY"
  done
  if command -v node > /dev/null; then
    measure "node.js $(node --version), 1 process" 8081 8444 100000 node "$SAMPLES/benchmark_node.js" "$CERT" "$KEY"
  fi
  if [ -x "$RUST" ]; then
    for server in hyper actix; do
      for threads in 1 4 8; do
        measure "$(threads $server $threads)" 8082 8445 400000 "$RUST" $server $threads "$CERT" "$KEY"
      done
    done
  fi
done

# The median of each value, in the order of the measurements
awk -F '\t' '
  { key = $1 "\t" $2; if (!(key in n)) order[++keys] = key; v[key, ++n[key]] = $3 }
  END {
    for (k = 1; k <= keys; k++) {
      key = order[k]; m = n[key]
      for (i = 1; i <= m; i++) s[i] = v[key, i] + 0
      for (i = 2; i <= m; i++) for (j = i; j > 1 && s[j - 1] > s[j]; j--) { t = s[j]; s[j] = s[j - 1]; s[j - 1] = t }
      print key "\t" s[int((m + 1) / 2)] "\t" s[1] "\t" s[m]
    }
  }' "$RESULTS" > "$SUMMARY"

echo "64 connections, HTTP/2 with 10 requests at once on each. Median, lowest and highest of $ROUNDS rounds:"
awk -F '\t' '
  function value(x, unit) { return unit ~ /MB/ ? sprintf("%.1f", x) : sprintf("%d", x) }
  { printf "%-30s %-28s %10s %10s %10s\n", $1, $2, value($3, $2), value($4, $2), value($5, $2) }' "$SUMMARY"
uptime

if [ -n "$OUTPUT" ]; then
  {
    echo "# $(date -u '+%Y-%m-%d %H:%M UTC'), commit $(git -C "$SAMPLES" rev-parse --short HEAD 2>/dev/null)," \
         "$(uname -sm), $(sysctl -n machdep.cpu.brand_string 2>/dev/null || grep -m1 'model name' /proc/cpuinfo | cut -d: -f2)"
    echo "# server	value	median	lowest	highest"
    cat "$SUMMARY"
  } > "$OUTPUT"
  echo "Saved in $OUTPUT"
fi
