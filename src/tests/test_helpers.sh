#!/bin/bash
# Shared helpers for jpws shell tests. This file is intended to be sourced.

JPWS_TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
JPWS_ROOT_DIR="$(cd "$JPWS_TESTS_DIR/.." && pwd)"

jpws_need_cmd() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "Missing required command: $1" >&2
        return 1
    fi
}

# Resolve an environment override before a test changes directory. Relative
# paths are relative to the directory from which the test was invoked.
jpws_resolve_from() {
    local base="$1"
    local path="$2"

    if [[ "$path" == /* ]]; then
        printf '%s\n' "$path"
    else
        printf '%s/%s\n' "$base" "$path"
    fi
}

# Build the application under a caller-owned temporary directory. Keeping this
# command here prevents tests from accidentally exercising a checked-in binary.
jpws_build_test_binary() {
    local output="$1"

    jpws_need_cmd g++ || return 1
    if [[ ! -d "$(dirname "$output")" ]]; then
        echo "Build output directory does not exist: $(dirname "$output")" >&2
        return 1
    fi

    g++ -std=c++23 -O2 -pipe \
        -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wformat-security \
        -Wconversion -Wsign-conversion \
        -I"$JPWS_ROOT_DIR" \
        "$JPWS_ROOT_DIR/args.cpp" \
        "$JPWS_ROOT_DIR/file_utils.cpp" \
        "$JPWS_ROOT_DIR/jpeg_process.cpp" \
        "$JPWS_ROOT_DIR/jpeg_warning_check.cpp" \
        "$JPWS_ROOT_DIR/jpws.cpp" \
        -lturbojpeg -ljpeg -o "$output"
    chmod 0755 "$output"
}

jpws_extract_output_image() {
    sed -n 's/.*polyglot image: \([^ ]*\) (.*/\1/p' "$1" | tail -n 1
}

# Reject malformed, empty, and header-only manifests before a shell loop can
# silently turn them into a zero-test success.
jpws_validate_manifest() {
    local manifest="$1"

    JPWS_MANIFEST="$manifest" python3 - <<'PY'
import os
import re
import sys
from pathlib import Path, PurePosixPath

manifest = Path(os.environ["JPWS_MANIFEST"])
try:
    text = manifest.read_text(encoding="utf-8")
except (OSError, UnicodeError) as exc:
    sys.exit(f"Unable to read golden manifest {manifest}: {exc}")

lines = text.splitlines()
expected_header = ["case_id", "option", "script_rel", "golden_rel"]
if not lines:
    sys.exit("Golden manifest is empty")
if lines[0].split("\t") != expected_header:
    sys.exit("Golden manifest has an invalid header")
if len(lines) == 1:
    sys.exit("Golden manifest contains no test cases")

expected_rows = {
    "default_hello": (
        ".",
        "testdata/scripts/script_hello.ps1",
        "golden/default_hello/polyglot.jpg",
    ),
    "default_block": (
        ".",
        "testdata/scripts/script_block.ps1",
        "golden/default_block/polyglot.jpg",
    ),
}
actual_rows = {}
for line_number, line in enumerate(lines[1:], start=2):
    if not line:
        sys.exit(f"Golden manifest has a blank row at line {line_number}")
    fields = line.split("\t")
    if len(fields) != 4 or any(not field for field in fields):
        sys.exit(f"Golden manifest has a malformed row at line {line_number}")

    case_id, option, script_rel, golden_rel = fields
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", case_id):
        sys.exit(f"Golden manifest has an unsafe case id at line {line_number}")
    if case_id in actual_rows:
        sys.exit(f"Golden manifest repeats case id {case_id!r}")
    if option != ".":
        sys.exit(f"Golden manifest has an invalid option at line {line_number}")

    for label, value in (("script", script_rel), ("golden", golden_rel)):
        path = PurePosixPath(value)
        if path.is_absolute() or ".." in path.parts or "." in path.parts:
            sys.exit(
                f"Golden manifest has an unsafe {label} path at line {line_number}"
            )
    actual_rows[case_id] = (option, script_rel, golden_rel)

if actual_rows != expected_rows:
    missing = sorted(expected_rows.keys() - actual_rows.keys())
    unexpected = sorted(actual_rows.keys() - expected_rows.keys())
    changed = sorted(
        case_id
        for case_id in expected_rows.keys() & actual_rows.keys()
        if expected_rows[case_id] != actual_rows[case_id]
    )
    details = []
    if missing:
        details.append(f"missing cases: {', '.join(missing)}")
    if unexpected:
        details.append(f"unexpected cases: {', '.join(unexpected)}")
    if changed:
        details.append(f"changed mappings: {', '.join(changed)}")
    sys.exit("Golden manifest does not match the expected case set (" + "; ".join(details) + ")")
PY
}

# Assert the byte-level JPG/PowerShell layout and script roundtrip. The final
# EOI check is deliberately strict: bytes after EOI are not a valid jpws tail.
jpws_assert_polyglot_structure() {
    local poly="$1"
    local script="$2"
    local option="${3:-.}"

    JPWS_POLY="$poly" JPWS_SCRIPT="$script" JPWS_OPTION="$option" python3 - <<'PY'
import os
import sys
from pathlib import Path

try:
    data = Path(os.environ["JPWS_POLY"]).read_bytes()
    script = Path(os.environ["JPWS_SCRIPT"]).read_bytes()
except OSError as exc:
    sys.exit(str(exc))

option = os.environ["JPWS_OPTION"]
if option not in ("", ".", "default"):
    sys.exit(f"unknown jpws option {option!r}")

# jpws strips a leading UTF-8 BOM before embedding.
if script.startswith(b"\xEF\xBB\xBF"):
    script = script[3:]

if data[:2] != b"\xFF\xD8":
    sys.exit("missing SOI marker")
if data[-2:] != b"\xFF\xD9":
    sys.exit("missing final EOI marker")

jfif_comment = b"XTW\n<#"
if data[0x0C:0x0C + len(jfif_comment)] != jfif_comment:
    sys.exit("JFIF comment block not at 0x0C")

# ICC lengths are serialized inside the opening PowerShell comment. In
# particular, neither length may insert an early '#>' into that header.
icc_offset = 20
first_close = 438
script_offset = 444
if data[icc_offset:icc_offset + 2] != b"\xFF\xE2":
    sys.exit("missing ICC APP2 marker at offset 20")
if data[24:38] != b"ICC_PROFILE\x00\x01\x01":
    sys.exit("invalid ICC APP2 identifier")
if data[42:48] != b"_jpws_":
    sys.exit("ICC _jpws_ marker missing")
if data.find(b"#>") != first_close:
    sys.exit("opening PowerShell comment closed before the template boundary")
if data[first_close:script_offset] != b"#>cls;":
    sys.exit("invalid PowerShell script prefix")
if data[script_offset:script_offset + len(script)] != script:
    sys.exit("embedded script not found verbatim at its expected offset")

# The two previously conflicting payload lengths need a neutral padding byte.
padding_size = int(len(script) in (8594, 8610))
segment_size = int.from_bytes(data[22:24], "big")
profile_size = int.from_bytes(data[38:42], "big")
if segment_size != 428 + len(script) + padding_size:
    sys.exit("ICC APP2 segment length does not match its payload")
if profile_size != segment_size - 16:
    sys.exit("ICC profile length does not match the APP2 segment length")
segment_end = icc_offset + 2 + segment_size
trailer_offset = script_offset + len(script)
if data[trailer_offset:trailer_offset + 6] != b"\r\n<#\r\n":
    sys.exit("missing reopened PowerShell comment after the script")
padding = data[trailer_offset + 6:segment_end]
if padding != b"\x00" * padding_size:
    sys.exit("ICC size padding is not neutral comment content")
if data[segment_end:segment_end + 1] != b"\xFF":
    sys.exit("ICC APP2 length does not end at the next JPEG marker")

# Walk JPEG markers from segment_end to the final EOI to locate the final scan's
# last entropy segment, then verify that "#>" appears exactly once after the ICC
# profile as "#>\r#" inside that segment with no CR/LF between it and EOI.
pos = segment_end
in_scan = False
entropy_start = None
eoi_offset = None
n = len(data)
while pos < n:
    if in_scan:
        ff = data.find(b"\xFF", pos)
        if ff == -1:
            sys.exit("missing EOI inside final scan")
        pos = ff
    if pos >= n or data[pos] != 0xFF:
        sys.exit("expected JPEG marker")
    marker_offset = pos
    while pos < n and data[pos] == 0xFF:
        pos += 1
    if pos >= n:
        sys.exit("truncated JPEG marker")
    marker = data[pos]
    pos += 1
    if in_scan and marker == 0x00:
        continue
    if in_scan and 0xD0 <= marker <= 0xD7:
        entropy_start = pos
        continue
    if marker == 0xD9:
        if not in_scan or pos != n or pos - marker_offset != 2:
            sys.exit("invalid final EOI marker")
        eoi_offset = marker_offset
        break
    in_scan = False
    if marker in (0x00, 0xD8, 0x01) or (0xD0 <= marker <= 0xD7):
        sys.exit(f"unexpected JPEG marker 0x{marker:02X}")
    if pos + 2 > n:
        sys.exit("truncated JPEG segment length")
    seg_len = int.from_bytes(data[pos:pos + 2], "big")
    if seg_len < 2 or pos + seg_len > n:
        sys.exit("invalid JPEG segment length")
    pos += seg_len
    if marker == 0xDA:
        in_scan = True
        entropy_start = pos

if eoi_offset is None or entropy_start is None:
    sys.exit("missing final JPEG scan or EOI")

first_post_close = data.find(b"#>", segment_end, eoi_offset)
if first_post_close == -1:
    sys.exit("missing embedded closing '#>' in final JPEG scan")
if data.find(b"#>", first_post_close + 1, eoi_offset) != -1:
    sys.exit("unexpected duplicate '#>' in JPEG image data")
if first_post_close < entropy_start:
    sys.exit("closing '#>' appeared before the final scan entropy segment")
if data[first_post_close:first_post_close + 4] != b"#>\r#":
    sys.exit(f"embedded tail mismatch: got {data[first_post_close:first_post_close + 4].hex()}")
trailer = data[first_post_close + 4:eoi_offset]
if b"\n" in trailer or b"\r" in trailer:
    sys.exit(f"embedded tail trailer contains CR/LF: {trailer.hex()}")
PY
}

# Parse only: never execute the JPEG prefix or the embedded PowerShell script.
# PowerShell is optional so the byte-level regressions remain portable.
jpws_assert_powershell_parses() {
    if ! command -v pwsh >/dev/null 2>&1; then
        return 0
    fi

    JPWS_POLY="$1" pwsh -NoLogo -NoProfile -NonInteractive -Command '
        $tokens = $null
        $errors = $null
        $null = [System.Management.Automation.Language.Parser]::ParseFile(
            $env:JPWS_POLY, [ref]$tokens, [ref]$errors)
        if ($errors.Count -ne 0) {
            foreach ($error in $errors) {
                [Console]::Error.WriteLine($error.ToString())
            }
            exit 1
        }
    '
}

# Execute a harmless generated polyglot under pwsh and check stdout, stderr,
# error count, and exit status independently. Because bytes 0..15 must remain a
# valid JPEG SOI + JFIF header before "<#" at offset 16, PowerShell emits one
# documented non-terminating CommandNotFoundException before "cls;" and the
# embedded script run. Any additional or different error fails the check.
jpws_assert_powershell_executes() {
    local poly="$1"
    local expected_stdout="$2"

    if ! command -v pwsh >/dev/null 2>&1; then
        return 0
    fi

    local out_file err_file rc
    out_file="$(mktemp)"
    err_file="$(mktemp)"
    set +e
    TERM=dumb NO_COLOR=1 JPWS_POLY="$poly" JPWS_EXPECTED="$expected_stdout" \
    pwsh -NoLogo -NoProfile -NonInteractive -Command '
        $Error.Clear()
        $fullPath = (Resolve-Path -LiteralPath $env:JPWS_POLY).Path
        $tokens = $null
        $parseErrors = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseFile(
            $fullPath, [ref]$tokens, [ref]$parseErrors)
        if ($parseErrors.Count -ne 0) {
            foreach ($pe in $parseErrors) { [Console]::Error.WriteLine($pe.ToString()) }
            exit 1
        }
        $captured = & ($ast.GetScriptBlock()) 2>&1
        $nonErrors = @($captured | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] })
        $errors = @($captured | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] })
        if ($errors.Count -ne 1) {
            [Console]::Error.WriteLine("Expected exactly 1 leading-header error, got $($errors.Count)")
            foreach ($e in $errors) { [Console]::Error.WriteLine($e.ToString()) }
            exit 1
        }
        if ($errors[0].FullyQualifiedErrorId -ne "CommandNotFoundException") {
            [Console]::Error.WriteLine("Unexpected error id: $($errors[0].FullyQualifiedErrorId)")
            exit 1
        }
        $joined = ($nonErrors | ForEach-Object { $_.ToString() }) -join "`n"
        if ($joined -ne $env:JPWS_EXPECTED) {
            [Console]::Error.WriteLine("Unexpected stdout: [$joined]")
            exit 1
        }
        [Console]::Out.WriteLine($joined)
        [Console]::Error.WriteLine($errors[0].Exception.Message)
    ' >"$out_file" 2>"$err_file"
    rc=$?
    set -e

    local ok=0
    if [[ "$rc" -ne 0 ]]; then
        echo "pwsh execution exited with status $rc" >&2
        cat "$err_file" >&2
        ok=1
    elif [[ "$(cat "$out_file")" != "$expected_stdout" ]]; then
        echo "pwsh execution stdout mismatch" >&2
        cat "$out_file" >&2
        ok=1
    elif ! grep -Fq "not recognized" "$err_file"; then
        echo "pwsh execution stderr missing expected leading-header CommandNotFoundException" >&2
        cat "$err_file" >&2
        ok=1
    fi

    # Also verify direct `pwsh -File` invocation exits 0 and emits expected output + header error.
    if [[ "$ok" -eq 0 ]]; then
        set +e
        TERM=dumb NO_COLOR=1 pwsh -NoLogo -NoProfile -NonInteractive -File "$poly" >"$out_file" 2>"$err_file"
        rc=$?
        set -e
        if [[ "$rc" -ne 0 ]] || [[ "$(cat "$out_file")" != "$expected_stdout" ]] || ! grep -Fq "not recognized" "$err_file"; then
            echo "pwsh -File execution check failed (rc=$rc)" >&2
            cat "$err_file" >&2
            ok=1
        fi
    fi

    rm -f -- "$out_file" "$err_file"
    return "$ok"
}

jpws_build_jpeg_checker() {
    local output="$1"

    jpws_need_cmd g++ || return 1
    g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion \
        "$JPWS_TESTS_DIR/jpeg_decode_check.cpp" -ljpeg -o "$output"
}

jpws_assert_jpeg_decodes() {
    if [[ -n "${JPWS_JPEG_CHECKER:-}" ]]; then
        "$JPWS_JPEG_CHECKER" "$1" || return 1
    fi
    ffmpeg -hide_banner -loglevel error -i "$1" -f null - >/dev/null 2>&1
}
