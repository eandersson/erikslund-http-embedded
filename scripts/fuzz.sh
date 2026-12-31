#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

# One hour by default. Shorter: DURATION_SECONDS=60 scripts/fuzz.sh
IMAGE=erikslund-http-fuzz
BUILD_VOLUME=erikslund-http-fuzz-build
# Kept between runs, so each campaign starts from the coverage the last one reached.
CORPUS_VOLUME=erikslund-http-fuzz-corpus
REPORT_DIR="fuzz/logs/$(date -u +%Y%m%dT%H%M%SZ)"

# Half the machine by default, rounded up, so it stays usable during a run.
: "${FUZZ_CPUS:=$((($(docker info --format '{{.NCPU}}') + 1) / 2))}"

# Keep Git Bash from rewriting the container side of volume mounts.
export MSYS_NO_PATHCONV=1
SOURCE_DIR=$(pwd -W 2>/dev/null || pwd)

echo "==> image"
docker build -t erikslund-http-build docker
docker build -t "$IMAGE" fuzz

mkdir -p "$REPORT_DIR"
echo "==> report: $REPORT_DIR"

# Repeats, because a signal can arrive before the container runs, when a stop has no effect.
stop_campaign() {
    while kill -0 "$campaign" 2>/dev/null; do
        docker stop "$IMAGE" >/dev/null 2>&1 || true
        sleep 0.2
    done
}

# In the background, because bash runs a trap only between foreground commands.
{
    docker run --rm --init --name "$IMAGE" --cpus "$FUZZ_CPUS" \
        -v "$SOURCE_DIR:/src:ro" \
        -v "$BUILD_VOLUME:/build" \
        -v "$CORPUS_VOLUME:/corpus" \
        -v "$SOURCE_DIR/$REPORT_DIR:/report" \
        -e DURATION_SECONDS -e WORKERS_PER_TARGET -e TARGETS -e MEMORY_LIMIT_MB \
        "$@" \
        "$IMAGE" 2>&1 | tee "$REPORT_DIR/run.log"
} &
campaign=$!
trap stop_campaign INT TERM
wait "$campaign"
