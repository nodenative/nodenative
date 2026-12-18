#!/bin/sh
# Compares the medians of two runs of benchmark.sh, saved with its OUTPUT argument.
# usage: samples/benchmark_compare.sh OLD NEW
OLD=${1:?usage: $0 OLD NEW}
NEW=${2:?usage: $0 OLD NEW}
grep '^#' "$OLD" | head -1 | sed 's/^# /old: /'
grep '^#' "$NEW" | head -1 | sed 's/^# /new: /'
awk -F '\t' '
  /^#/ { next }
  FNR == NR { old[$1 "\t" $2] = $3; next }
  {
    key = $1 "\t" $2
    if (key in old && old[key] > 0) {
      change = sprintf("%+.1f%%", ($3 - old[key]) * 100 / old[key])
    } else {
      change = "new"
    }
    printf "%-30s %-28s %10s %10s %8s\n", $1, $2, (key in old) ? old[key] : "-", $3, change
  }' "$OLD" "$NEW"
