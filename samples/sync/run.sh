#!/usr/bin/env bash
# Runs the sync sample: five mirror processes and the feed. Waits until each mirror holds the feed's latest values
# (the same checksum), stops them all, and prints the latency of each transport from their last report.
#   samples/sync/run.sh [BUILD_DIR] [TICKS_PER_SYMBOL]      e.g. samples/sync/run.sh out/cmake 10000
#   SYNC_IO=busy samples/sync/run.sh                          the mirrors read without sleeping (a core each)
set -euo pipefail
cd "$(dirname "$0")/../.."
# pwd -W: in Git's bash on Windows, the path for the programs (C:/..., not /c/...)
build=$(cd "${1:-out/cmake}" && { pwd -W 2>/dev/null || pwd; })
export SYNC_COUNT=${2:-10000}
export SYNC_CERTS=${SYNC_CERTS:-$build/test-certs}
logs=$(mktemp -d "${TMPDIR:-/tmp}/sync.XXXXXX")
mirrors=(tcp tls udp quic shm)
pids=()

stop() {
  for pid in ${pids[@]+"${pids[@]}"}; do kill "$pid" 2>/dev/null || true; done
  wait 2>/dev/null || true
  pids=()
}
trap stop EXIT

for mirror in "${mirrors[@]}"; do
  "$build/sync" -c "samples/sync/mirror-$mirror.yaml" -i "sync-$mirror" > "$logs/$mirror.log" 2>&1 &
  pids+=($!)
done
sleep 1 # the mirrors connect again every second: the feed may come later
"$build/sync" -c samples/sync/feed.yaml -i sync-feed > "$logs/feed.log" 2>&1 &
pids+=($!)
echo "feed and ${#mirrors[@]} mirrors running, logs in $logs"

# Until every process says done or complete, 90 s at most. A process that ends before stops the wait: it failed.
names=("${mirrors[@]}" feed)
deadline=$((SECONDS + 90))
while [ $SECONDS -lt $deadline ]; do
  finished=0
  failed=0
  for i in "${!names[@]}"; do
    if grep -qE 'done:|complete:' "$logs/${names[$i]}.log"; then
      finished=$((finished + 1))
    elif ! kill -0 "${pids[$i]}" 2>/dev/null; then
      failed=1
      echo "${names[$i]} ended early:" >&2
      tail -3 "$logs/${names[$i]}.log" >&2
    fi
  done
  [ "$failed" -eq 1 ] || [ "$finished" -eq ${#names[@]} ] && break
  sleep 0.1
done
stop # each mirror logs its latencies at its stop

feed=$(grep -o 'checksum [0-9a-f]*' "$logs/feed.log" | head -1 || true)
echo "feed: ${feed:-not done}"
status=0
printf '%-6s %-10s %-28s %s\n' mirror state "received, missed, late" "latency from the feed's publish"
for mirror in "${mirrors[@]}"; do
  line=$(grep 'complete:' "$logs/$mirror.log" | head -1 || true)
  sum=$(grep -o 'checksum [0-9a-f]*' <<< "$line" || true)
  if [ -n "$line" ] && [ "$sum" = "$feed" ]; then state="in sync"; else state="NOT IN SYNC"; status=1; fi
  counts=$(sed -n 's/.*; \([0-9]*\) received, \([0-9]*\) missed, \([0-9]*\) late.*/\1, \2, \3/p' <<< "$line")
  latency=$(grep 'checker from-feed' "$logs/$mirror.log" | tail -1 | grep -o 'p50 [^,]*, .*p99 [^,]*, ' |
    sed 's/p75 .*p99/p99/' || true)
  printf '%-6s %-10s %-28s %s\n' "$mirror" "$state" "${counts:-}" "${latency%, }"
done
exit $status
