#!/bin/bash
# CLI regressions for filenames, script-size limits, and ICC/PowerShell layout.
set -euo pipefail

TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INVOKED_FROM="$(pwd -P)"
COVER="$TESTS/testdata/covers/cover.jpg"

# shellcheck source=tests/test_helpers.sh
source "$TESTS/test_helpers.sh"

jpws_need_cmd python3
jpws_need_cmd mkfifo
jpws_need_cmd timeout

if [[ ! -f "$COVER" ]]; then
    echo "Missing cover fixture: $COVER" >&2
    exit 1
fi

WORKDIR="$(mktemp -d)"
cleanup() {
    local status=$?
    if [[ -n "${WORKDIR:-}" && -d "$WORKDIR" ]]; then
        rm -rf -- "$WORKDIR"
    fi
    return "$status"
}
trap cleanup EXIT

# JPWS is an explicit escape hatch for testing a particular executable. The
# normal path always compiles the current sources into the temporary directory.
if [[ -n "${JPWS:-}" ]]; then
    JPWS="$(jpws_resolve_from "$INVOKED_FROM" "$JPWS")"
else
    JPWS="$WORKDIR/jpws"
    echo "Building current jpws sources for CLI tests..."
    jpws_build_test_binary "$JPWS"
fi
if [[ ! -x "$JPWS" ]]; then
    echo "Missing jpws executable: $JPWS" >&2
    exit 1
fi

cd "$WORKDIR"

PASS=0
FAIL=0

pass() {
    echo "[PASS] $1"
    PASS=$((PASS + 1))
}

fail() {
    echo "[FAIL] $1" >&2
    FAIL=$((FAIL + 1))
}

check_generated_output() {
    local run_log="$1"
    local script="$2"
    local option="$3"
    local output

    output="$(jpws_extract_output_image "$run_log")"
    if [[ -z "$output" || "$output" != "$(basename -- "$output")" || ! -f "$output" ]]; then
        echo "Output image was not reported or created" >&2
        return 1
    fi
    jpws_assert_polyglot_structure "$output" "$script" "$option" || return 1
    jpws_assert_powershell_parses "$output" || return 1
}

run_layout_case() {
    local name="$1"
    local script="$2"
    local option="${3:-default}"
    local run_log="$name.log"
    local -a command=("$JPWS")

    if [[ "$option" == "alt" ]]; then
        command+=("-alt")
    fi
    command+=(cover.jpg "$script")
    if ! "${command[@]}" >"$run_log" 2>&1; then
        fail "$name: jpws exited unsuccessfully"
        cat "$run_log" >&2
    elif LC_ALL=C grep -q $'\033' "$run_log"; then
        fail "$name: terminal escape sequence in redirected output"
    elif check_generated_output "$run_log" "$script" "$option"; then
        pass "$name"
    else
        fail "$name: invalid ICC or PowerShell layout"
    fi
}

if ! command -v pwsh >/dev/null 2>&1; then
    echo "PowerShell is unavailable; skipping optional parser checks."
fi

# --info advertises the exact FFE2-limited script cap and security notice.
info_out="$("$JPWS" --info)"
if echo "$info_out" | grep -q "Max script size is 9812 bytes."; then
    pass "info_script_size"
else
    fail "info_script_size: unexpected --info text"
fi
if echo "$info_out" | grep -q "Security notice:" && echo "$info_out" | grep -q "plaintext executable PowerShell"; then
    pass "info_security_notice"
else
    fail "info_security_notice: missing security notice in --info"
fi

# Tested executable must not be world-writable.
bin_mode="$(stat -c '%a' "$JPWS")"
if (( (8#$bin_mode & 8#0002) == 0 )); then
    pass "binary_not_world_writable"
else
    fail "binary_not_world_writable: executable $JPWS has mode $bin_mode"
fi

# 9813 bytes passes the old 10KB file check and then dies in validateProfileSizes.
python3 - <<'PY'
from pathlib import Path

def sized_script(size):
    prefix = b"Write-Output 'jpws-layout-check'\n#"
    return prefix + b"A" * (size - len(prefix) - 1) + b"\n"

Path("too_big.ps1").write_bytes(b"A" * 9813)
Path("just_right.ps1").write_bytes(sized_script(9812))
for size in (8593, 8594, 8595, 8609, 8610, 8611):
    Path(f"size_{size}.ps1").write_bytes(sized_script(size))
for size in (8594, 8610, 9809, 9812):
    Path(f"bom_{size}.ps1").write_bytes(b"\xEF\xBB\xBF" + sized_script(size))
Path("bom_9813.ps1").write_bytes(b"\xEF\xBB\xBF" + b"A" * 9813)
PY
cp "$COVER" cover.jpg

if err="$("$JPWS" cover.jpg too_big.ps1 2>&1)"; then
    fail "oversized_script: jpws accepted a 9813-byte script"
elif echo "$err" | grep -q "PowerShell script exceeds maximum size limit"; then
    pass "oversized_script"
else
    fail "oversized_script: wrong error: $err"
fi

# Spaces and parentheses are valid filename characters.
cp "$COVER" "My Photo.jpg"
printf 'Write-Host hello-from-space-name\n' > "script (1).ps1"
set +e
space_out="$("$JPWS" "My Photo.jpg" "script (1).ps1" 2>&1)"
space_rc=$?
set -e
if echo "$space_out" | grep -q "Unsupported characters in filename arguments"; then
    fail "filename_spaces: still rejected by charset check"
elif [[ "$space_rc" -eq 0 ]]; then
    printf '%s\n' "$space_out" > filename_spaces.log
    if check_generated_output filename_spaces.log "script (1).ps1" default; then
        pass "filename_spaces"
    else
        fail "filename_spaces: invalid generated output"
    fi
else
    fail "filename_spaces: rejected for a different reason: $space_out"
fi

# Exact payload cap must still be accepted by the file-size check.
set +e
cap_out="$("$JPWS" cover.jpg just_right.ps1 2>&1)"
cap_rc=$?
set -e
if echo "$cap_out" | grep -q "PowerShell script exceeds maximum size limit"; then
    fail "exact_script_cap: 9812-byte script rejected as too large"
elif echo "$cap_out" | grep -q "profile segment (FFE2) exceeds"; then
    fail "exact_script_cap: 9812-byte script still hits FFE2 limit"
elif [[ "$cap_rc" -eq 0 ]]; then
    printf '%s\n' "$cap_out" > exact_script_cap.log
    if check_generated_output exact_script_cap.log just_right.ps1 default; then
        pass "exact_script_cap"
    else
        fail "exact_script_cap: invalid generated output"
    fi
else
    fail "exact_script_cap: unexpected error: $cap_out"
fi

# At payload sizes 8594 and 8610, the unpadded APP2 segment/profile lengths
# respectively serialize as '#>'. Adjacent sizes must retain normal lengths.
for size in 8593 8594 8595 8609 8610 8611; do
    run_layout_case "icc_length_$size" "size_$size.ps1"
done
for size in 8594 8610; do
    run_layout_case "icc_length_alt_$size" "size_$size.ps1" alt
    run_layout_case "icc_length_bom_$size" "bom_$size.ps1"
done
# The 9812-byte cap applies to the embedded payload after stripping an optional
# 3-byte UTF-8 BOM: 9812 + BOM (9815 bytes on disk) fits, 9813 + BOM is rejected.
run_layout_case exact_script_cap_bom_9809 bom_9809.ps1
run_layout_case exact_script_cap_bom_9812 bom_9812.ps1
if bom_big_err="$("$JPWS" cover.jpg bom_9813.ps1 2>&1)"; then
    fail "oversized_bom_script: jpws accepted a 9813-byte payload with UTF-8 BOM"
elif echo "$bom_big_err" | grep -q "PowerShell script exceeds maximum size limit"; then
    pass "oversized_bom_script"
else
    fail "oversized_bom_script: wrong error: $bom_big_err"
fi

# Opening a FIFO must not block before the regular-file check.
mkfifo script_fifo.ps1
set +e
fifo_out="$(timeout 10s "$JPWS" cover.jpg script_fifo.ps1 2>&1)"
fifo_rc=$?
set -e
if [[ "$fifo_rc" -eq 124 ]]; then
    fail "fifo_input: jpws blocked while opening a named pipe"
elif [[ "$fifo_rc" -eq 0 ]]; then
    fail "fifo_input: jpws accepted a named pipe"
elif echo "$fifo_out" | grep -q "is not a regular file"; then
    pass "fifo_input"
else
    fail "fifo_input: wrong error: $fifo_out"
fi

# Leading PowerShell constructs that become syntactically invalid after the
# polyglot header ("using namespace/module/assembly" and script-level attributes
# before param()) must be rejected with an actionable diagnostic.
printf 'using namespace System.IO\nWrite-Output "hi"\n' > using_namespace.ps1
printf 'using module Microsoft.PowerShell.Utility\nWrite-Output "hi"\n' > using_module.ps1
printf 'using assembly System.Drawing\nWrite-Output "hi"\n' > using_assembly.ps1
printf '[CmdletBinding()]\nparam($x)\nWrite-Output $x\n' > leading_attr.ps1

for case_name in using_namespace using_module using_assembly; do
    if err="$("$JPWS" cover.jpg "$case_name.ps1" 2>&1)"; then
        fail "$case_name: jpws accepted leading using statement"
    elif echo "$err" | grep -q "UsingMustBeAtStartOfScript"; then
        pass "$case_name"
    else
        fail "$case_name: wrong error: $err"
    fi
done

if err="$("$JPWS" cover.jpg leading_attr.ps1 2>&1)"; then
    fail "leading_script_attribute: jpws accepted leading script attribute"
elif echo "$err" | grep -q "script-level attribute"; then
    pass "leading_script_attribute"
else
    fail "leading_script_attribute: wrong error: $err"
fi

# Leading param() emits a clear warning to stderr but still generates the polyglot.
printf "param([switch]\$Music)\nWrite-Output 'param-warning-check'\n" > leading_param.ps1
if ! "$JPWS" cover.jpg leading_param.ps1 >param_warn.out 2>param_warn.err; then
    fail "param_block_warning: jpws failed on leading param() script"
elif grep -q "Warning: PowerShell script begins with a param() block." param_warn.err \
     && grep -q 'Read \$args instead' param_warn.err \
     && check_generated_output param_warn.out leading_param.ps1 default; then
    pass "param_block_warning"
else
    fail "param_block_warning: missing warning or invalid output (stderr: $(cat param_warn.err))"
fi

# Harmless execution regression test (exercises stdout, stderr, and exit status
# independently when pwsh is available).
printf "Write-Output 'jpws-exec-regression-ok'\n" > exec_harmless.ps1
if ! "$JPWS" cover.jpg exec_harmless.ps1 >exec_harmless.log 2>&1; then
    fail "exec_harmless: jpws exited unsuccessfully"
elif check_generated_output exec_harmless.log exec_harmless.ps1 default; then
    exec_poly="$(jpws_extract_output_image exec_harmless.log)"
    if jpws_assert_powershell_executes "$exec_poly" "jpws-exec-regression-ok"; then
        pass "exec_harmless"
    else
        fail "exec_harmless: pwsh execution check failed"
    fi
else
    fail "exec_harmless: invalid polyglot output"
fi

# JPWS_STATS=1 emits structured pipeline diagnostics to stderr without
# affecting stdout or the generated output.
if ! JPWS_STATS=1 "$JPWS" cover.jpg exec_harmless.ps1 >stats.out 2>stats.err; then
    fail "jpws_stats: jpws exited unsuccessfully"
elif grep -q "^jpws-stats: status=ok transforms=.* encodes=.* resizes=.* inspections=.* first_fallback=.* dims=.* bytes=.* warnings=" stats.err \
     && ! grep -q "jpws-stats:" stats.out; then
    pass "jpws_stats"
else
    fail "jpws_stats: unexpected stats output"
    cat stats.err >&2
fi

# Malformed UTF-8 scripts must be rejected.
printf 'Write-Host "\xff\xfe"\n' > bad_utf8.ps1
if err="$("$JPWS" cover.jpg bad_utf8.ps1 2>&1)"; then
    fail "malformed_utf8_script: jpws accepted invalid UTF-8 script"
elif echo "$err" | grep -q "not valid UTF-8"; then
    pass "malformed_utf8_script"
else
    fail "malformed_utf8_script: wrong error: $err"
fi

# Diagnostic paths with control/escape characters in argv[0] or filenames must
# never leak raw terminal escape bytes to stderr.
esc_argv0=$'jp\x1b[31mws'
set +e
argv0_err="$(exec -a "$esc_argv0" "$JPWS" 2>&1)"
argv0_rc=$?
set -e
if [[ "$argv0_rc" -ne 0 ]] && ! printf '%s' "$argv0_err" | LC_ALL=C grep -q $'\033'; then
    pass "sanitized_argv0_diagnostic"
else
    fail "sanitized_argv0_diagnostic: raw escape leaked or unexpected exit $argv0_rc"
fi

esc_path=$'missing\x1b[31m.ps1'
set +e
path_err="$("$JPWS" cover.jpg "$esc_path" 2>&1)"
path_rc=$?
set -e
if [[ "$path_rc" -ne 0 ]] && ! printf '%s' "$path_err" | LC_ALL=C grep -q $'\033'; then
    pass "sanitized_path_diagnostic"
else
    fail "sanitized_path_diagnostic: raw escape leaked or unexpected exit $path_rc"
fi

# Tight JPWS_MAX_PIXEL_WORK budget must reject without saving output.
mkdir -p budget_dir
set +e
budget_err="$(cd budget_dir && JPWS_MAX_PIXEL_WORK=1 "$JPWS" "$WORKDIR/cover.jpg" "$WORKDIR/exec_harmless.ps1" 2>&1)"
budget_rc=$?
set -e
if [[ "$budget_rc" -ne 0 ]] && echo "$budget_err" | grep -q "budget exhausted" \
   && [[ -z "$(ls -A budget_dir)" ]]; then
    pass "budget_exhausted_cli"
else
    fail "budget_exhausted_cli: rc=$budget_rc err=$budget_err"
fi

# -alt with a missing operand must report Usage, not misinterpret -alt as the image path.
set +e
alt_missing_err="$("$JPWS" -alt cover.jpg 2>&1)"
alt_missing_rc=$?
set -e
if [[ "$alt_missing_rc" -ne 0 ]] && echo "$alt_missing_err" | grep -q "Usage:" \
   && ! echo "$alt_missing_err" | grep -q "Invalid script extension"; then
    pass "alt_missing_operand"
else
    fail "alt_missing_operand: rc=$alt_missing_rc err=$alt_missing_err"
fi

# Standard output failures (/dev/full and closed pipe) must fail cleanly without
# exiting 0 or dying from SIGPIPE, and must preserve the published filename.
if [[ -w /dev/full ]]; then
    set +e
    "$JPWS" --info >/dev/full 2>info_dev_full.err
    info_full_rc=$?
    set -e
    if [[ "$info_full_rc" -eq 1 ]] && grep -q "Output Error:" info_dev_full.err; then
        pass "stdout_dev_full_info"
    else
        fail "stdout_dev_full_info: rc=$info_full_rc err=$(cat info_dev_full.err)"
    fi

    mkdir -p full_out_dir
    set +e
    (cd full_out_dir && JPWS_STATS=1 "$JPWS" "$WORKDIR/cover.jpg" "$WORKDIR/exec_harmless.ps1" >/dev/full 2>"$WORKDIR/full_run.err")
    full_run_rc=$?
    set -e
    full_created="$(ls -1 full_out_dir 2>/dev/null || true)"
    if [[ "$full_run_rc" -eq 1 ]] \
       && [[ -n "$full_created" ]] \
       && grep -q "Output Error:" full_run.err \
       && grep -qF "$full_created" full_run.err \
       && grep -q "^jpws-stats: status=error " full_run.err \
       && ! grep -q "^jpws-stats: status=ok " full_run.err; then
        pass "stdout_dev_full_completion"
    else
        fail "stdout_dev_full_completion: rc=$full_run_rc created=$full_created err=$(cat full_run.err)"
    fi
fi

mkdir -p pipe_out_dir
if python3 - "$JPWS" "$WORKDIR/cover.jpg" "$WORKDIR/exec_harmless.ps1" "$WORKDIR/pipe_out_dir" <<'PY'
import os, subprocess, sys
jpws, cover, script, out_dir = sys.argv[1:5]

def run_closed_stdout(cmd, cwd=None):
    r_fd, w_fd = os.pipe()
    os.close(r_fd)
    try:
        proc = subprocess.Popen(cmd, stdout=w_fd, stderr=subprocess.PIPE, cwd=cwd)
    finally:
        os.close(w_fd)
    _, err = proc.communicate(timeout=30)
    return proc.returncode, err.decode("utf-8", errors="replace")

rc_info, err_info = run_closed_stdout([jpws, "--info"])
assert rc_info == 1, f"--info closed pipe rc={rc_info}, err={err_info!r}"
assert "Output Error:" in err_info, f"--info closed pipe err={err_info!r}"

rc_run, err_run = run_closed_stdout([jpws, cover, script], cwd=out_dir)
created = sorted(os.listdir(out_dir))
assert rc_run == 1, f"run closed pipe rc={rc_run}, err={err_run!r}"
assert len(created) == 1, f"expected 1 created file, got {created}"
assert "Output Error:" in err_run, f"run closed pipe err={err_run!r}"
assert created[0] in err_run, f"published filename {created[0]} missing from err={err_run!r}"
PY
then
    pass "stdout_closed_pipe"
else
    fail "stdout_closed_pipe"
fi

echo
echo "CLI test summary: PASS=$PASS FAIL=$FAIL"
if [[ "$FAIL" -ne 0 ]]; then
    exit 1
fi
