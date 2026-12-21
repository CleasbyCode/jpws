#!/bin/bash
# Unit tests for JPEG bounds, transforms, work limits, tail safety, warning inspection,
# and atomic output publication.
set -euo pipefail

TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$TESTS/.." && pwd)"
WORKDIR="$(mktemp -d)"
OUT="$WORKDIR/jpws_unit_tests"
RUN_LOG="$WORKDIR/run.log"

cleanup() {
    local status=$?
    if [[ -n "${WORKDIR:-}" && -d "$WORKDIR" ]]; then
        rm -rf -- "$WORKDIR"
    fi
    return "$status"
}
trap cleanup EXIT

need_cmd() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "Missing required command: $1" >&2
        exit 1
    fi
}

need_cmd g++

g++ -std=c++23 -O1 -g -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$ROOT" \
    "$TESTS/unit/test_jpws.cpp" \
    "$TESTS/unit/test_jpeg_pipeline.cpp" \
    "$TESTS/unit/test_jpeg_warnings.cpp" \
    "$TESTS/unit/test_profile.cpp" \
    "$ROOT/args.cpp" \
    "$ROOT/file_utils.cpp" \
    "$ROOT/jpeg_warning_check.cpp" \
    -lturbojpeg -ljpeg \
    -o "$OUT"

set +e
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" "$OUT" >"$RUN_LOG" 2>&1
test_rc=$?
set -e

if [[ "$test_rc" -eq 0 ]]; then
    cat "$RUN_LOG"
elif grep -q "LeakSanitizer has encountered a fatal error" "$RUN_LOG"; then
    cat "$RUN_LOG" >&2
    echo "LeakSanitizer is unavailable in this environment; retrying with leak detection disabled." >&2
    ASAN_OPTIONS="${ASAN_OPTIONS:-}:detect_leaks=0" "$OUT"
else
    cat "$RUN_LOG" >&2
    exit "$test_rc"
fi
# Output publication runs as its own binary: it injects faults with GNU linker
# --wrap, which is kept away from the sanitizer build above. Also compile with
# -DJPWS_DISABLE_OPENAT2 so the component-by-component openat symlink fallback
# is exercised directly in addition to the openat2 path tested above.
OUTPUT_TEST="$WORKDIR/jpws_output_tests"
g++ -std=c++23 -O1 -g -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion \
    -DJPWS_DISABLE_OPENAT2 \
    -I"$ROOT" \
    "$TESTS/unit/test_output_file.cpp" \
    "$ROOT/file_utils.cpp" \
    -Wl,--wrap=open,--wrap=openat,--wrap=fstat,--wrap=write,--wrap=fsync,--wrap=close,--wrap=linkat,--wrap=renameat2,--wrap=link,--wrap=unlinkat \
    -o "$OUTPUT_TEST"
"$OUTPUT_TEST"

echo "Unit tests passed."
