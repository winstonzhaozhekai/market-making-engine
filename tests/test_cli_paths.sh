#!/bin/sh
# The engine log must not overwrite the capture being replayed, even through
# a path alias.
set -eu
bin=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir "$dir/sub"
"$bin" --iterations 200 --quiet --event-log "$dir/run.bin" > /dev/null
cp "$dir/run.bin" "$dir/orig.bin"
if "$bin" --mode replay --replay "$dir/run.bin" --engine-log "$dir/sub/../run.bin" --quiet > /dev/null 2>&1; then
    echo "replay accepted an engine log that aliases its input"; exit 1
fi
cmp -s "$dir/run.bin" "$dir/orig.bin" || { echo "input capture was modified"; exit 1; }
"$bin" --mode replay --replay "$dir/run.bin" --engine-log "$dir/engine.bin" --quiet > /dev/null

# Replay must use the rebate that was recorded.
"$bin" --iterations 200 --quiet --maker-rebate 0.002 --event-log "$dir/rebate.bin" > /dev/null
"$bin" --mode replay --replay "$dir/rebate.bin" --maker-rebate 0.002 --quiet > /dev/null
if "$bin" --mode replay --replay "$dir/rebate.bin" --quiet > /dev/null 2>&1; then
    echo "replay accepted a different maker rebate"; exit 1
fi

# A file-size limit stands in for a full disk. Both writers must fail the run.
for flag in --engine-log --event-log; do
    if (trap '' XFSZ; ulimit -f 1; "$bin" --iterations 100000 --quiet "$flag" "$dir/full.bin") \
        > /dev/null 2> "$dir/err"; then
        echo "truncated $flag returned success"; exit 1
    fi
    grep -q "write failed" "$dir/err"
done

# All execution reports arrive after the last market update in this run.
"$bin" --iterations 10000 --quiet --matching-latency-dist constant \
    --matching-latency-mean-ns 100000000 > "$dir/settled"
grep -q 'partial_fill_volume=15 mm_fill_count=5 mm_fill_volume=19 ' "$dir/settled"
grep -q '^Total Fills: 5$' "$dir/settled"
