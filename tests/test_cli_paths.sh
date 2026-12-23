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

# A write that fails (here: a file-size limit standing in for a full disk) is reported.
(trap '' XFSZ; ulimit -f 1; "$bin" --iterations 200000 --quiet --engine-log "$dir/full.bin" 2>&1 > /dev/null) |
    grep -q "write failed" || { echo "a truncated engine log was not reported"; exit 1; }
