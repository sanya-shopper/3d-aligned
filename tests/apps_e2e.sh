#!/bin/sh
#
# End to end through the actual binaries, not the library API.
#
# This is the layer the unit tests cannot reach: argument parsing, the
# listen/connect dance, the report BA prints, and whether aligned-dump can
# consume what BA produced.  BB runs with a shifted clock and an offset sensor
# phase so the run is not trivially aligned.
#
set -eu

BUILD=${BUILD:-build}
BA="$BUILD/ba"
BB="$BUILD/bb"
DUMP="$BUILD/aligned-dump"

for bin in "$BA" "$BB" "$DUMP"; do
    if [ ! -x "$bin" ]; then
        echo "missing $bin -- run make first" >&2
        exit 1
    fi
done

TMP=$(mktemp -d "$BUILD/apps_e2e_XXXXXX")
BA_PID=""
BB_PID=""

cleanup() {
    [ -n "$BA_PID" ] && kill "$BA_PID" 2>/dev/null || true
    [ -n "$BB_PID" ] && kill "$BB_PID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT

GEOM="--synthetic --width 32 --height 32 --format nv12 --fps 120"

# Port 0 lets the kernel pick, which keeps concurrent runs of this script from
# colliding; BA prints what it got and BB is told afterwards.
"$BA" $GEOM \
    --port 0 --bind 127.0.0.1 \
    --root "$TMP/runs" \
    --frames 30 --trials 2 \
    --warmup-ms 200 --probes 16 --tight-us 500 --keep-all \
    > "$TMP/ba.out" 2> "$TMP/ba.err" &
BA_PID=$!

PORT=""
i=0
while [ $i -lt 100 ]; do
    PORT=$(sed -n 's/^BA listening on port \([0-9]*\).*/\1/p' "$TMP/ba.err" | head -1)
    [ -n "$PORT" ] && break
    # If BA died, stop waiting for a port it will never print.
    if ! kill -0 "$BA_PID" 2>/dev/null; then
        break
    fi
    sleep 0.1
    i=$((i + 1))
done

if [ -z "$PORT" ]; then
    echo "BA never reported a port" >&2
    cat "$TMP/ba.err" >&2
    exit 1
fi
echo "BA listening on port $PORT"

"$BB" $GEOM \
    --host 127.0.0.1 --port "$PORT" \
    --synth-phase-us 3000 \
    --clock-offset-ms 5000 \
    > "$TMP/bb.out" 2> "$TMP/bb.err" &
BB_PID=$!

wait "$BA_PID"
BA_RC=$?
BA_PID=""
wait "$BB_PID"
BB_RC=$?
BB_PID=""

if [ "$BA_RC" -ne 0 ]; then
    echo "BA exited $BA_RC" >&2
    cat "$TMP/ba.err" >&2
    exit 1
fi
if [ "$BB_RC" -ne 0 ]; then
    echo "BB exited $BB_RC" >&2
    cat "$TMP/bb.err" >&2
    exit 1
fi

PAIRS_DIR=$(sed -n 's/^matched pairs directory *: *//p' "$TMP/ba.out")
PAIRS=$(sed -n 's/^matched pairs  *: *//p' "$TMP/ba.out" | head -1)

if [ -z "$PAIRS_DIR" ] || [ -z "$PAIRS" ]; then
    echo "BA did not report a pairs directory and count" >&2
    cat "$TMP/ba.out" >&2
    exit 1
fi
if [ ! -d "$PAIRS_DIR" ]; then
    echo "reported pairs directory does not exist: $PAIRS_DIR" >&2
    exit 1
fi
if [ "$PAIRS" -lt 20 ]; then
    echo "only $PAIRS pairs from 30 frames a side; expected at least 20" >&2
    cat "$TMP/ba.out" >&2
    exit 1
fi
echo "BA reported $PAIRS pairs in $PAIRS_DIR"

# Every promised artefact must actually be on disk.
for f in pairs.csv frames_ma.csv frames_mb.csv ma.slab mb.slab; do
    if [ ! -f "$PAIRS_DIR/$f" ]; then
        echo "missing $PAIRS_DIR/$f" >&2
        exit 1
    fi
done
if [ ! -f "$PAIRS_DIR/../run.txt" ]; then
    echo "missing run.txt" >&2
    exit 1
fi

# The consumer path: read every pair back and check the pixels match the
# metadata they were paired under.
if ! "$DUMP" --verify-synth "$PAIRS_DIR" > "$TMP/dump.out" 2>&1; then
    echo "aligned-dump failed" >&2
    cat "$TMP/dump.out" >&2
    exit 1
fi
if ! grep -q '^synthetic stamp mismatches: 0$' "$TMP/dump.out"; then
    echo "aligned-dump found stamp mismatches" >&2
    cat "$TMP/dump.out" >&2
    exit 1
fi

DUMP_PAIRS=$(sed -n 's/^pairs: \([0-9]*\).*/\1/p' "$TMP/dump.out" | head -1)
if [ "$DUMP_PAIRS" != "$PAIRS" ]; then
    echo "BA reported $PAIRS pairs but the reader found $DUMP_PAIRS" >&2
    exit 1
fi

# Extraction is part of the documented workflow, so check it produces files.
if ! "$DUMP" --extract 0 --out "$TMP" "$PAIRS_DIR" > /dev/null 2>&1; then
    echo "aligned-dump --extract failed" >&2
    exit 1
fi
if [ ! -f "$TMP/pair-00000-ma.pgm" ] || [ ! -f "$TMP/pair-00000-mb.pgm" ]; then
    echo "--extract did not write both PGM files" >&2
    exit 1
fi

echo "apps e2e ok: $PAIRS pairs, reader agreed, stamps verified"
