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
    -Wl,--wrap=open,--wrap=openat,--wrap=fstat,--wrap=fstatat,--wrap=read,--wrap=write,--wrap=fsync,--wrap=close,--wrap=linkat,--wrap=renameat2,--wrap=link,--wrap=unlinkat \
    -o "$OUTPUT_TEST"
"$OUTPUT_TEST"

# Allocation-failure regression tests for Dynamic AC Refinement-Bit Embedding
# (verify zero double-frees and zero leaks on OOM at every allocation point).
OOM_TEST="$WORKDIR/jpws_embed_oom_tests"
g++ -std=c++23 -O1 -g -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion \
    -I"$ROOT" \
    "$TESTS/unit/test_embed_oom.cpp" \
    "$ROOT/jpeg_warning_check.cpp" \
    -ljpeg -ldl \
    -o "$OOM_TEST"
"$OOM_TEST"

RUST_CSHIM="$ROOT/../rust_port/src/cshim/warning_check.c"
if [[ -f "$RUST_CSHIM" ]]; then
    OOM_CSHIM_OBJ="$WORKDIR/warning_check_cshim.o"
    OOM_CSHIM_TEST="$WORKDIR/jpws_embed_oom_cshim_tests"
    gcc -O1 -g -Wall -Wextra -Wpedantic -c "$RUST_CSHIM" -o "$OOM_CSHIM_OBJ"
    g++ -std=c++23 -O1 -g -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion \
        -DJPWS_TEST_CSHIM \
        "$TESTS/unit/test_embed_oom.cpp" \
        "$OOM_CSHIM_OBJ" \
        -ljpeg -ldl \
        -o "$OOM_CSHIM_TEST"
    "$OOM_CSHIM_TEST"
fi

# Raw RGB resizer regression tests across SSE2 (ASan+UBSan), scalar, and native
# SIMD tiers (plus FMA when supported by the host CPU).
run_with_asan() {
    local bin="$1"
    local log="$WORKDIR/resizer_run.log"
    set +e
    ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" "$bin" >"$log" 2>&1
    local rc=$?
    set -e
    if [[ "$rc" -eq 0 ]]; then
        cat "$log"
    elif grep -q "LeakSanitizer has encountered a fatal error" "$log"; then
        cat "$log" >&2
        ASAN_OPTIONS="${ASAN_OPTIONS:-}:detect_leaks=0" "$bin"
    else
        cat "$log" >&2
        exit "$rc"
    fi
}

RESIZER_SSE2="$WORKDIR/jpws_resizer_sse2"
g++ -std=c++23 -O2 -g -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$ROOT" "$TESTS/unit/test_resizer.cpp" -o "$RESIZER_SSE2"
run_with_asan "$RESIZER_SSE2"

RESIZER_SCALAR="$WORKDIR/jpws_resizer_scalar"
g++ -std=c++23 -O2 -DSTBIR_NO_SIMD -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion \
    -I"$ROOT" "$TESTS/unit/test_resizer.cpp" -o "$RESIZER_SCALAR"
"$RESIZER_SCALAR"

RESIZER_NATIVE="$WORKDIR/jpws_resizer_native"
g++ -std=c++23 -O2 -g -march=native -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$ROOT" "$TESTS/unit/test_resizer.cpp" -o "$RESIZER_NATIVE"
run_with_asan "$RESIZER_NATIVE"

native_macros="$(g++ -march=native -dM -E -x c++ /dev/null)"
if [[ "$native_macros" == *"#define __FMA__"* ]]; then
    RESIZER_FMA="$WORKDIR/jpws_resizer_fma"
    g++ -std=c++23 -O2 -g -march=native -DSTBIR_USE_FMA -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion \
        -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
        -I"$ROOT" "$TESTS/unit/test_resizer.cpp" -o "$RESIZER_FMA"
    run_with_asan "$RESIZER_FMA"
fi

# Verify that the Rust port's vendored stb_image_resize2.h copy stays byte-identical
# to the C++ tree's copy whenever both trees are present in the same checkout.
RUST_STB_HEADER="$ROOT/../rust_port/src/stb_image/include/stb_image_resize2.h"
if [[ -f "$RUST_STB_HEADER" ]]; then
    if ! cmp -s "$ROOT/stb_image/include/stb_image_resize2.h" "$RUST_STB_HEADER"; then
        echo "FAIL: src/stb_image/include/stb_image_resize2.h and rust_port/src/stb_image/include/stb_image_resize2.h differ!" >&2
        exit 1
    fi
fi

echo "Unit tests passed."
