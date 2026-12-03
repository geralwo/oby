#!/bin/bash
# Time every benchmark and report the best and the median of N runs.
#
#   benchmarks/run.sh [runs] [--bundle]
#
# `runs` defaults to 5. With `--bundle`, each benchmark is also compiled into a
# standalone executable and timed, which is the startup number (no compilation,
# no source files).
#
# `best` is the number to compare across phases: it is the least-contended run,
# so it moves least with whatever else the machine is doing. The opcode counts
# are the stable signal; these wall times corroborate them — see
# plans/vm_optimization.md.
set -euo pipefail
cd "$(dirname "$0")/.." || exit 1

RUNS=5
BUNDLE=0
for arg in "$@"; do
    case "$arg" in
        --bundle) BUNDLE=1 ;;
        *[!0-9]*) echo "usage: $0 [runs] [--bundle]" >&2; exit 2 ;;
        *) RUNS="$arg" ;;
    esac
done

BIN="./build/oby"
if [ ! -x "$BIN" ]; then
    echo "error: $BIN is not built (run ./compile.sh)" >&2
    exit 1
fi

# Milliseconds since the epoch. `date +%s%N` is GNU; the fallback is a
# second-resolution clock, which is only useful for the bundle numbers.
now_ms() {
    local ns
    ns=$(date +%s%N 2>/dev/null) || { echo "$(($(date +%s) * 1000))"; return; }
    echo "$((ns / 1000000))"
}

# The median of the samples on stdin, one per line.
median() {
    sort -n | awk '{ v[NR] = $1 } END { print v[int((NR + 1) / 2)] }'
}

# The smallest sample: the least-contended run, and the closest to the work's
# true cost. On a shared machine this is the stable number; the median moves
# with whatever else is running.
best() {
    sort -n | head -1
}

# $1 = label, $2.. = the command. Runs once to warm up, then RUNS times.
run_one() {
    local label="$1"
    shift
    local i start end
    local samples=""

    "$@" > /dev/null 2>&1 || { printf '%-12s FAILED\n' "$label"; return; }
    for ((i = 0; i < RUNS; i++)); do
        start=$(now_ms)
        "$@" > /dev/null 2>&1
        end=$(now_ms)
        samples="$samples$((end - start))"$'\n'
    done
    printf '%-12s best %5d ms   median %5d ms\n' "$label" \
           "$(printf '%s' "$samples" | best)" \
           "$(printf '%s' "$samples" | median)"
}

printf '%-12s %s\n' "benchmark" "$RUNS runs"
printf '%-12s %s\n' "------------" "--------"
for f in benchmarks/*.oby; do
    run_one "$(basename "$f" .oby)" "$BIN" "$f"
done

if [ "$BUNDLE" = 1 ]; then
    echo
    printf '%-12s %s\n' "bundled" "$RUNS runs (startup included)"
    printf '%-12s %s\n' "------------" "-------------------------"
    for f in benchmarks/*.oby; do
        name=$(basename "$f" .oby)
        out="build/bench-$name"
        if ! "$BIN" --bundle "$f" "$out" > /dev/null 2>&1; then
            printf '%-12s BUNDLE FAILED\n' "$name"
            continue
        fi
        run_one "$name" "$out"
    done
fi
