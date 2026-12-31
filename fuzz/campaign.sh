#!/usr/bin/env bash
set -euo pipefail

# Build every fuzz target, run them side by side for DURATION_SECONDS, then replay what they found.
: "${DURATION_SECONDS:=3600}"
: "${TARGETS:=request connection json text config}"
: "${MAX_INPUT_BYTES:=4096}"
: "${INPUT_TIMEOUT_SECONDS:=10}"
: "${BUILD_DIR:=/build}"
: "${CORPUS_DIR:=/corpus}"
: "${REPORT_DIR:=/report}"

# A worker peaks near 600 MB. A limit close to that would report healthy workers as out of memory.
MIN_MEMORY_LIMIT_MB=1024
MAX_MEMORY_LIMIT_MB=2048
MAX_WORKERS_PER_TARGET=3

# Three quarters of what is free, or of the container's own limit if that is lower.
memory_budget_mb() {
    local free_kb limit_bytes
    free_kb=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    limit_bytes=$(cat /sys/fs/cgroup/memory.max 2>/dev/null || echo max)
    if [ "$limit_bytes" != max ] && [ $((limit_bytes / 1024)) -lt "$free_kb" ]; then
        free_kb=$((limit_bytes / 1024))
    fi
    echo $((free_kb * 3 / 4 / 1024))
}

# Print a value held between a lowest and a highest one.
clamp() {
    echo $(($1 < $2 ? $2 : $1 > $3 ? $3 : $1))
}

# Fit the workers into memory: first a lower limit for each, then fewer workers per target.
TARGET_COUNT=$(wc -w <<<"$TARGETS")
MEMORY_BUDGET_MB=$(memory_budget_mb)
: "${WORKERS_PER_TARGET:=$(
    clamp $((MEMORY_BUDGET_MB / TARGET_COUNT / MIN_MEMORY_LIMIT_MB)) 1 "$MAX_WORKERS_PER_TARGET")}"
: "${MEMORY_LIMIT_MB:=$(
    clamp $((MEMORY_BUDGET_MB / TARGET_COUNT / WORKERS_PER_TARGET)) \
        "$MIN_MEMORY_LIMIT_MB" "$MAX_MEMORY_LIMIT_MB")}"

RUNTIME=$(echo /usr/lib/llvm-*/lib/clang/*/lib/linux/libclang_rt.fuzzer-x86_64.a)

# Abort instead of exiting: only a signal reaches libFuzzer from UBSan's separate runtime.
export ASAN_OPTIONS=abort_on_error=1:detect_stack_use_after_return=1:strict_string_checks=1
export UBSAN_OPTIONS=abort_on_error=1:print_stacktrace=1

echo "==> configure and build: $TARGETS"
cmake -S /src/fuzz -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Debug -DLIBFUZZER_RUNTIME="$RUNTIME" \
    >"$REPORT_DIR/build.log"
# shellcheck disable=SC2086 # One word per target.
cmake --build "$BUILD_DIR" -j"$(nproc)" --target $(printf 'fuzz_%s ' $TARGETS) \
    >>"$REPORT_DIR/build.log" 2>&1 || { tail -40 "$REPORT_DIR/build.log"; exit 1; }

# Name a corpus file by its SHA-1, as libFuzzer does, so a crashing entry can be found and removed.
add_to_corpus() {
    local target=$1 scratch
    scratch=$(mktemp)
    cat >"$scratch"
    mv "$scratch" "$CORPUS_DIR/$target/$(sha1sum <"$scratch" | cut -d' ' -f1)"
}

# The leading bytes are control bytes: mode, then piece size.
seed() {
    printf '%b' "$2" | add_to_corpus "$1"
}

write_seeds() {
    local host='Host: a\r\n'
    seed request "\\0\\7GET /a/b?q=%41&v=b+c HTTP/1.1\\r\\n$host\\r\\n"
    seed request "\\0\\40POST /s HTTP/1.1\\r\\n${host}Content-Length: 5\\r\\n\\r\\nhello"
    seed request "\\1\\2GET / HTTP/1.1\\r\\n$host\\r\\n"
    seed request "\\0\\377GET http://a:80/x HTTP/1.0\\r\\n\\r\\n"

    seed connection "\\0\\377GET / HTTP/1.1\\r\\n${host}Accept-Encoding: gzip\\r\\n\\r\\n$(
        )HEAD /files/x HTTP/1.1\\r\\n$host\\r\\nGET /to/b HTTP/1.1\\r\\n$host\\r\\n"
    seed connection "\\2\\3POST /echo?v=a%20b HTTP/1.1\\r\\n${host}$(
        )Content-Length: 5\\r\\n\\r\\nhello"
    seed connection "\\4\\17POST /json HTTP/1.1\\r\\n${host}Content-Type: application/json\\r\\n$(
        )Content-Length: 40\\r\\n\\r\\n{\"name\":\"a\",\"count\":1,\"samples\":[1.5,2]}"
    seed connection "\\1\\377GET /stream HTTP/1.1\\r\\n$host\\r\\n"

    local document='{"title":"a","enabled":true,"total":1,"small":-1,"ratio":1.5,"level":1,'
    document+='"entries":[{"name":"b","weight":2,"note":null}],"series":{"c":[1,2]},'
    document+='"parent":{"name":"d"}}'
    seed json "$document"

    seed text '<a href="x">&\\ %41+%zz \xc3\xa9\xff'
    seed text '10.0.0.0/8\n::1\nfd00::/8'
    seed text 'W/"a", "b", *'

    local example
    for example in /src/conf/*.example.yml; do
        { printf '\0'; cat "$example"; } | add_to_corpus config
    done
    seed config '\1{"listeners":[{"port":8080}],"limits":{"max_header_count":8}}'
}

for target in request connection json text config; do
    mkdir -p "$CORPUS_DIR/$target" "$REPORT_DIR/$target"
done
write_seeds

# Fuzz until the deadline, starting again after each finding. A worker that stops for any other
# reason fails the campaign, because the rest of its hour would silently go untested.
run_worker() {
    local target=$1 log="$REPORT_DIR/$1-$2.log" status remaining finding
    local prefix="$REPORT_DIR/$1/$2-" started="$REPORT_DIR/$1-$2.started"
    while remaining=$((DEADLINE - SECONDS)) && [ "$remaining" -gt 0 ]; do
        status=0
        touch "$started"
        # Not -fork: the prebuilt runtime's fork mode crashes while merging larger targets.
        "$BUILD_DIR/fuzz_$target" "$CORPUS_DIR/$target" \
            -max_total_time="$remaining" -max_len="$MAX_INPUT_BYTES" \
            -timeout="$INPUT_TIMEOUT_SECONDS" -rss_limit_mb="$MEMORY_LIMIT_MB" \
            -dict=/src/fuzz/http.dict -print_final_stats=1 -close_fd_mask=3 \
            -artifact_prefix="$prefix" >>"$log" 2>&1 || status=$?
        [ "$status" -ne 0 ] || continue
        # Look for the file, not for a log line: a UBSan abort can end the process before it logs.
        finding=$(find "$REPORT_DIR/$target" -path "$prefix*" ! -name '*slow-unit*' \
            -newer "$started" | head -1)
        if [ -z "$finding" ]; then
            echo "==> FAIL: fuzz_$target exited with $status and no finding; see $log"
            return 1
        fi
        # Drop a corpus entry that now crashes, or every restart would stop on it.
        rm -f "$CORPUS_DIR/$target/${finding##*-}"
    done
    rm -f "$started"
}

FAILURE_PATTERN='broken promise: .*|contract violation .*|runtime error: .*'
FAILURE_PATTERN+="|Assertion '.*' failed|ERROR: (Address|Leak)Sanitizer: [a-zA-Z-]+"
FAILURE_PATTERN+='|ERROR: libFuzzer: (timeout|out-of-memory)'

# One line naming the cause, so a thousand inputs that hit one bug read as one finding.
cause_of() {
    local message frame
    # Drop the values UBSan prints, which differ between inputs that hit the same line.
    message=$(grep -aom1 -E "$FAILURE_PATTERN" "$1" |
        sed -E '/^runtime error/s/-?[0-9]+/N/g' || true)
    frame=$(grep -aom1 -E '/src/(src|include|fuzz/fuzz_[a-z]+\.cpp)[^ ]*:[0-9]+' "$1" || true)
    echo "${message:-did not fail when replayed alone; see the worker logs} (${frame:-no frame})"
}

replay() {
    "$BUILD_DIR/fuzz_$1" -timeout="$INPUT_TIMEOUT_SECONDS" -rss_limit_mb="$MEMORY_LIMIT_MB" \
        "$2" >"$2.txt" 2>&1 || true
    printf '%s\t%s\t%s\n' "$(cause_of "$2.txt")" "$(stat -c %s "$2")" "$1/$(basename "$2")"
}
export -f replay cause_of
export BUILD_DIR INPUT_TIMEOUT_SECONDS MEMORY_LIMIT_MB FAILURE_PATTERN

echo "==> fuzz for ${DURATION_SECONDS}s, $WORKERS_PER_TARGET workers per target," \
    "up to $MEMORY_LIMIT_MB MB each"
readonly DEADLINE=$((SECONDS + DURATION_SECONDS))
workers=()
for target in $TARGETS; do
    for ((worker = 1; worker <= WORKERS_PER_TARGET; worker++)); do
        run_worker "$target" "$worker" &
        workers+=($!)
    done
done

failed=0
for worker in "${workers[@]}"; do
    wait "$worker" || failed=1
done

for target in $TARGETS; do
    # A worker stopped on its first inputs prints neither counter, so a missing line counts as 0.
    executed=$(cat "$REPORT_DIR/$target"-*.log |
        awk '/number_of_executed_units:/ { total += $2 } END { print total + 0 }')
    coverage=$(cat "$REPORT_DIR/$target"-*.log |
        awk '/ cov: / {
                 for (field = 1; field < NF; ++field)
                     if ($field == "cov:" && $(field + 1) + 0 > most)
                         most = $(field + 1) + 0
             }
             END { print most + 0 }')
    echo "==> $target: $executed inputs, $coverage edges," \
        "$(find "$CORPUS_DIR/$target" -type f | wc -l) corpus files"
    if [ "$executed" -eq 0 ]; then
        echo "==> FAIL: fuzz_$target ran no inputs"
        failed=1
    fi
done

echo "==> replay findings"
for target in $TARGETS; do
    find "$REPORT_DIR/$target" -type f -regextype posix-extended \
        -regex '.*/[0-9]+-(crash|leak|oom|timeout)-[0-9a-f]+' -print0 |
        xargs -0 -r -P "$(nproc)" -I{} bash -c 'replay "$1" "$2"' _ "$target" {}
done | sort -t$'\t' -k1,1 -k2,2n >"$REPORT_DIR/findings.tsv"

if [ -s "$REPORT_DIR/findings.tsv" ]; then
    failed=1
    # The smallest input of each cause sorts first, so it is the example to debug.
    awk -F'\t' '
        !($1 in count) { causes[++total] = $1; example[$1] = $3 }
        { ++count[$1] }
        END {
            for (cause = 1; cause <= total; ++cause)
                printf "==> FOUND (%d inputs) %s\n      example: %s\n", count[causes[cause]],
                       causes[cause], example[causes[cause]]
        }' "$REPORT_DIR/findings.tsv"
fi

if [ "$failed" -ne 0 ]; then
    echo "==> FUZZ FAILED"
    exit 1
fi
echo "==> FUZZ CLEAN"
