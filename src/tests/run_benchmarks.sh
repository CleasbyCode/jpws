#!/bin/bash
# Repeatable performance regression benchmark suite for jpws (C++ or Rust).
#
# Measures median elapsed time, CPU time, peak RSS, compression count, resize
# count, coefficient inspection count, first fallback position, output
# dimensions, output size, and decoder warning status across a diverse corpus
# of photographic and synthetic covers.
set -euo pipefail

TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INVOKED_FROM="$(pwd -P)"
COVER_FIXTURE="$TESTS/testdata/covers/cover.jpg"
SCRIPT_FIXTURE="$TESTS/testdata/scripts/script_hello.ps1"
PHOTO_FIXTURE="$TESTS/../../rust_port/src/pwsh_scripts/G9RVg_rWEAAZXrk.jpeg"

# shellcheck source=tests/test_helpers.sh
source "$TESTS/test_helpers.sh"

RUNS=3
INCLUDE_LARGE=0

usage() {
    cat <<'EOF'
Usage: tests/run_benchmarks.sh [options]

Options:
  --runs N      Number of executions per cover (default: 3).
  --large       Include maximum-pixel-count (5000x5000, 25 MP) cover.
  -h, --help    Show this help.

Environment:
  JPWS_BIN      Use this executable instead of compiling the current C++ sources.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --runs)
            [[ $# -ge 2 ]] || { echo "--runs requires an integer argument" >&2; exit 2; }
            RUNS="$2"; shift 2;;
        --large)
            INCLUDE_LARGE=1; shift;;
        -h|--help)
            usage; exit 0;;
        *)
            echo "Unknown option: $1" >&2; usage; exit 2;;
    esac
done

jpws_need_cmd python3

WORKDIR="$(mktemp -d)"
cleanup() {
    local status=$?
    if [[ -n "${WORKDIR:-}" && -d "$WORKDIR" ]]; then
        rm -rf -- "$WORKDIR"
    fi
    return "$status"
}
trap cleanup EXIT

if [[ -n "${JPWS_BIN:-}" ]]; then
    BIN="$(jpws_resolve_from "$INVOKED_FROM" "$JPWS_BIN")"
else
    BIN="$WORKDIR/jpws"
    echo "Building release jpws binary for benchmarks..."
    g++ -std=c++23 -O3 -pipe \
        -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wformat-security \
        -Wconversion -Wsign-conversion -DNDEBUG -flto=auto \
        -I"$JPWS_ROOT_DIR" \
        "$JPWS_ROOT_DIR/args.cpp" \
        "$JPWS_ROOT_DIR/file_utils.cpp" \
        "$JPWS_ROOT_DIR/jpeg_process.cpp" \
        "$JPWS_ROOT_DIR/jpeg_warning_check.cpp" \
        "$JPWS_ROOT_DIR/jpws.cpp" \
        -lturbojpeg -ljpeg -o "$BIN"
fi

if [[ ! -x "$BIN" ]]; then
    echo "Missing jpws executable: $BIN" >&2
    exit 1
fi

# Generate the benchmark corpus in a separate process so PIL's resident memory
# does not affect child peak-RSS measurements in the timing harness below.
JPWS_WORKDIR="$WORKDIR" \
JPWS_COVER="$COVER_FIXTURE" \
JPWS_PHOTO="$PHOTO_FIXTURE" \
JPWS_LARGE="$INCLUDE_LARGE" \
python3 - <<'PY'
import json
import os
import random
from pathlib import Path
from PIL import Image

work = Path(os.environ["JPWS_WORKDIR"])
cover_fixture = Path(os.environ["JPWS_COVER"])
photo_fixture = Path(os.environ["JPWS_PHOTO"])
include_large = os.environ["JPWS_LARGE"] == "1"

covers_dir = work / "covers"
covers_dir.mkdir()
covers = []

# 1. Small compatible repository fixture (512x512)
covers.append(("repo_512", str(cover_fixture)))

# 2. Real photographic cover if present
if photo_fixture.is_file():
    covers.append(("photo_870x648", str(photo_fixture)))

# 3. EXIF orientation 6 on non-MCU-aligned dimensions (510x511)
im = Image.open(cover_fixture).resize((510, 511))
exif = Image.Exif()
exif[274] = 6
p = covers_dir / "exif_510x511.jpg"
im.save(p, quality=92, exif=exif)
covers.append(("exif_510x511", str(p)))

# 4. Solid grey 512x512 (flat scan rejection case)
p = covers_dir / "solid_512.jpg"
Image.new("RGB", (512, 512), (128, 128, 128)).save(p, quality=90)
covers.append(("solid_512", str(p)))

# 5. High-detail synthetic texture (768x512)
random.seed(42)
im = Image.new("RGB", (768, 512))
im.putdata([
    (
        (x * 13 ^ y * 7 ^ random.randrange(64)) & 255,
        (x * 5 + y * 11 ^ random.randrange(64)) & 255,
        (x * 17 ^ y * 3 + random.randrange(64)) & 255,
    )
    for y in range(512)
    for x in range(768)
])
p = covers_dir / "detail_768x512.jpg"
im.save(p, quality=95)
covers.append(("detail_768x512", str(p)))

# 6. Upscaled 1080p fixture
p = covers_dir / "upscaled_1080p.jpg"
Image.open(cover_fixture).resize((1920, 1080), Image.Resampling.BICUBIC).save(p, quality=92)
covers.append(("upscaled_1080p", str(p)))

# 7. Smooth gradient (1200x800)
im = Image.new("RGB", (1200, 800))
im.putdata([
    (x * 255 // 1200, y * 255 // 800, ((x + y) * 127) // 2000)
    for y in range(800)
    for x in range(1200)
])
p = covers_dir / "gradient_1200x800.jpg"
im.save(p, quality=92)
covers.append(("gradient_1200x800", str(p)))

# 8. Grayscale (1024x768)
p = covers_dir / "gray_1024x768.jpg"
Image.open(cover_fixture).convert("L").resize((1024, 768)).save(p, quality=92)
covers.append(("gray_1024x768", str(p)))

# 9. Baseline vs progressive JPEG (800x600)
base_im = Image.open(cover_fixture).resize((800, 600), Image.Resampling.BICUBIC)
p_base = covers_dir / "baseline_800x600.jpg"
base_im.save(p_base, quality=92, progressive=False)
covers.append(("baseline_800x600", str(p_base)))
p_prog = covers_dir / "progressive_800x600.jpg"
base_im.save(p_prog, quality=92, progressive=True)
covers.append(("progressive_800x600", str(p_prog)))

# 10. Randomised high-entropy pixels (1600x1000)
random.seed(99)
raw = random.randbytes(1600 * 1000 * 3)
p = covers_dir / "noise_1600x1000.jpg"
Image.frombytes("RGB", (1600, 1000), raw).save(p, quality=92)
covers.append(("noise_1600x1000", str(p)))

# 11. Optional maximum-pixel-count cover (5000x5000, 25 MP)
if include_large:
    p = covers_dir / "solid_5000x5000.jpg"
    Image.new("RGB", (5000, 5000), (128, 128, 128)).save(p, quality=90)
    covers.append(("solid_5000x5000", str(p)))

(work / "corpus.json").write_text(json.dumps(covers))
PY

JPWS_BIN="$BIN" \
JPWS_WORKDIR="$WORKDIR" \
JPWS_SCRIPT="$SCRIPT_FIXTURE" \
JPWS_RUNS="$RUNS" \
python3 - <<'PY'
import json
import os
import re
import statistics
import subprocess
import time
from pathlib import Path

bin_path = Path(os.environ["JPWS_BIN"])
work = Path(os.environ["JPWS_WORKDIR"])
script_fixture = Path(os.environ["JPWS_SCRIPT"])
runs = int(os.environ["JPWS_RUNS"])
covers = [(name, Path(p)) for name, p in json.loads((work / "corpus.json").read_text())]

stats_re = re.compile(
    r"jpws-stats: status=(\S+) transforms=(\d+) decodes=(\d+) encodes=(\d+) "
    r"resizes=(\d+) inspections=(\d+) first_fallback=(\S+) dims=(\S+) bytes=(\d+) warnings=(\S+)"
)

# Use os.chdir + Popen(cwd=None) so Python uses posix_spawn/vfork and Linux
# wait4 ru_maxrss reflects the true child RSS rather than the parent's RSS.
def run_measured(cover_path, run_dir):
    env = os.environ.copy()
    env["JPWS_STATS"] = "1"
    prev_cwd = os.getcwd()
    os.chdir(run_dir)
    try:
        t0 = time.perf_counter()
        proc = subprocess.Popen(
            [str(bin_path), str(cover_path), str(script_fixture)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        _out_bytes = proc.stdout.read()
        err_bytes = proc.stderr.read()
        proc.stdout.close()
        proc.stderr.close()
        _, status, ru = os.wait4(proc.pid, 0)
        wall_ms = (time.perf_counter() - t0) * 1000.0
    finally:
        os.chdir(prev_cwd)
    rc = os.waitstatus_to_exitcode(status)
    proc.returncode = rc
    cpu_ms = (ru.ru_utime + ru.ru_stime) * 1000.0
    rss_mib = ru.ru_maxrss / 1024.0
    return rc, wall_ms, cpu_ms, rss_mib, err_bytes.decode("utf-8", errors="replace")

print(f"Benchmarking: {bin_path} (runs={runs})")
print()
header = (
    f"| {'Cover':<19} | {'InKiB':>7} | {'MedMs':>7} | {'CpuMs':>7} | {'RSS_MiB':>7} | "
    f"{'Enc':>3} | {'Res':>3} | {'Insp':>4} | {'FbPos':>5} | {'OutDims':>9} | {'OutKiB':>7} | {'Warn':>4} | {'Status':<6} |"
)
sep = (
    f"|{'-'*21}|{'-'*9}|{'-'*9}|{'-'*9}|{'-'*9}|"
    f"{'-'*5}|{'-'*5}|{'-'*6}|{'-'*7}|{'-'*11}|{'-'*9}|{'-'*6}|{'-'*8}|"
)
print(header)
print(sep)

for name, path in covers:
    cover_runs = 1 if name == "solid_5000x5000" else runs
    walls, cpus, rsss = [], [], []
    last_stats = None
    last_rc = 0
    for r in range(cover_runs):
        run_dir = work / f"run_{name}_{r}"
        run_dir.mkdir()
        rc, wall_ms, cpu_ms, rss_mib, err = run_measured(path, run_dir)
        walls.append(wall_ms)
        cpus.append(cpu_ms)
        rsss.append(rss_mib)
        last_rc = rc
        m = stats_re.search(err)
        if m:
            last_stats = m.groups()
    med_wall = statistics.median(walls)
    med_cpu = statistics.median(cpus)
    max_rss = max(rsss)
    in_kib = path.stat().st_size / 1024.0
    if last_stats:
        status, _xform, _dec, enc, res, insp, fb, dims, out_bytes, warn = last_stats
        out_kib = int(out_bytes) / 1024.0
    else:
        status = "ok" if last_rc == 0 else f"err({last_rc})"
        enc = res = insp = "?"
        fb = dims = warn = "?"
        out_kib = 0.0
    print(
        f"| {name:<19} | {in_kib:>7.1f} | {med_wall:>7.1f} | {med_cpu:>7.1f} | {max_rss:>7.1f} | "
        f"{enc:>3} | {res:>3} | {insp:>4} | {fb:>5} | {dims:>9} | {out_kib:>7.1f} | {warn:>4} | {status:<6} |"
    )
PY
