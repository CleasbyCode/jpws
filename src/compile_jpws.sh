#!/bin/bash

# compile_jpws.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CXX="${CXX:-g++}"

opt_flag="-O3"
if [[ "${JPWS_OPT_SIZE:-0}" == "1" ]]; then
    opt_flag="-Os"
fi

compile_flags=(
    -std=c++23 "$opt_flag" -pipe
    -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wformat-security -Wconversion -Wsign-conversion
    -fvisibility=hidden -ffunction-sections -fdata-sections
    -fstack-protector-strong -fstack-clash-protection -fno-plt -ftrivial-auto-var-init=zero
    -D_FORTIFY_SOURCE=3 -D_GLIBCXX_ASSERTIONS
    -fPIE -DNDEBUG -s -flto=auto -fuse-linker-plugin
)

target_machine="$("$CXX" -dumpmachine)"
case "$target_machine" in
    x86_64-*|x86_64|i?86-*|i?86)
        compile_flags+=(-fcf-protection=full)
        ;;
    aarch64-*|aarch64|arm64-*|arm64)
        compile_flags+=(-mbranch-protection=standard)
        ;;
esac

if [[ "${JPWS_NATIVE:-0}" == "1" ]]; then
    compile_flags+=(-march=native)

    native_macros=$("$CXX" -march=native -dM -E -x c++ /dev/null)
    if [[ "$native_macros" == *"#define __FMA__"* ]]; then
        compile_flags+=(-DSTBIR_USE_FMA)
    fi
fi

"$CXX" "${compile_flags[@]}" \
    "$SCRIPT_DIR/args.cpp" "$SCRIPT_DIR/file_utils.cpp" \
    "$SCRIPT_DIR/jpeg_process.cpp" "$SCRIPT_DIR/jpeg_warning_check.cpp" \
    "$SCRIPT_DIR/jpws.cpp" \
    -lturbojpeg -ljpeg -pie -Wl,--gc-sections,-z,relro,-z,now,-z,noexecstack,-z,separate-code,--as-needed -o "$SCRIPT_DIR/jpws"

chmod 0755 "$SCRIPT_DIR/jpws"

echo "Compilation successful. Executable 'jpws' created."
