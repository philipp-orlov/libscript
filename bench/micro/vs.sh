#!/bin/sh
# vs.sh BIN [ROUNDS]: the micro suite on BIN against node and bun, whichever is on PATH.
B=$1; N=${2:-3}; D=$(dirname "$0")
for e in node bun; do
    if command -v $e > /dev/null 2>&1; then echo "== $e (A) vs $B (B)"; "$D/run.sh" "$e" "$B" "$N"; fi
done
