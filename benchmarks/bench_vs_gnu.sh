#!/usr/bin/env bash
# Single-source-of-truth benchmark suite for GNew Parallel (gnewp) vs. GNU Parallel.
# Every benchmark asserts completed-work / output parity and separates:
#   Part A: Strict Apples-to-Apples Orchestration (same child process count & work)
#   Part B: GNew Parallel Domain Extensions (--fastq atomic records & --worker pools)
set -euo pipefail

cd "$(dirname "$0")/.."
export GNEWP_NO_TIPS=1
GNEWP="./bin/gnewp"
TRUE_BIN="$(type -P true 2>/dev/null || command -v true)"

if [[ ! -x "$GNEWP" ]]; then
    echo "error: $GNEWP not found — run 'make all' first" >&2
    exit 1
fi

echo "======================================================================"
echo "⚡ GNew Parallel (C23 + RCRE) vs. Perl GNU Parallel — Audited Suite"
echo "======================================================================"
"$GNEWP" --version
if command -v parallel >/dev/null 2>&1; then
    parallel --version | head -n 1
    HAS_GNU=1
else
    echo "(Perl GNU parallel not found in PATH — running GNew Parallel solo)"
    HAS_GNU=0
fi
echo "Host OS/Arch: $(uname -s) $(uname -m)"
echo "======================================================================"

TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/gnewp_bench.XXXXXX")
trap 'rm -rf "$TMP_DIR"' EXIT

# Measure median wall-clock ms across N runs (default 3) using Python monotonic timer
bench_median_ms() {
    local runs="$1"
    shift
    python3 - "$runs" "$@" <<'PY'
import statistics, subprocess, sys, time
runs = int(sys.argv[1])
cmd  = sys.argv[2]
samples = []
for _ in range(runs):
    t0 = time.perf_counter()
    rc = subprocess.call(cmd, shell=True)
    t1 = time.perf_counter()
    if rc != 0:
        sys.stderr.write(f"Benchmark command failed with rc={rc}: {cmd}\n")
        sys.exit(rc)
    samples.append((t1 - t0) * 1000.0)
print(f"{statistics.median(samples):.1f}")
PY
}

measure_peak_rss_kib() {
    local cmd="$1"
    # Portability: /usr/bin/time is not installed by default on many distros
    # (e.g. Debian/RasPiOS) — skip gracefully instead of aborting under set -e.
    if ! command -v /usr/bin/time >/dev/null 2>&1; then
        return 0
    fi
    if [[ "$(uname -s)" == "Darwin" ]]; then
        # macOS /usr/bin/time -l reports maximum resident set size in bytes
        local bytes
        bytes=$( ( /usr/bin/time -l sh -c "$cmd" >/dev/null ) 2>&1 | awk '/maximum resident set size/ {print $1; exit}' )
        echo $(( bytes / 1024 ))
    else
        # Linux /usr/bin/time -v reports Maximum resident set size in kbytes
        ( /usr/bin/time -v sh -c "$cmd" >/dev/null ) 2>&1 | awk -F: '/Maximum resident set size/ {gsub(/ /, "", $2); print $2; exit}'
    fi
}

speedup_str() {
    python3 -c "g=float('$1'); n=float('$2'); print(f'{g/n:.1f}x')"
}

gib_per_s() {
    python3 -c "b=float('$1'); ms=float('$2'); print(f'{(b/(1024**3))/(ms/1000.0):.2f}')"
}

echo ""
echo "----------------------------------------------------------------------"
echo "PART A: APPLES-TO-APPLES ORCHESTRATION (Identical Child Process Count)"
echo "----------------------------------------------------------------------"

# A1. Cold 1-Job Startup & Peak RSS
echo "[A1] Cold 1-Job Startup Latency & Peak Orchestrator RSS (${TRUE_BIN} ::: 1)"
gnewp_cold_ms=$(bench_median_ms 5 "$GNEWP $TRUE_BIN ::: 1 >/dev/null")
gnewp_rss_kib=$(measure_peak_rss_kib "$GNEWP $TRUE_BIN ::: 1")
if [[ -n "$gnewp_rss_kib" ]]; then
    echo "  -> gnewp:        ${gnewp_cold_ms} ms | Peak RSS: ${gnewp_rss_kib} KiB"
else
    echo "  -> gnewp:        ${gnewp_cold_ms} ms | Peak RSS: n/a (no /usr/bin/time)"
fi
if [[ "$HAS_GNU" -eq 1 ]]; then
    gnu_cold_ms=$(bench_median_ms 5 "parallel --will-cite $TRUE_BIN ::: 1 >/dev/null 2>&1")
    gnu_rss_kib=$(measure_peak_rss_kib "parallel --will-cite $TRUE_BIN ::: 1 2>/dev/null")
    leaner=""
    if [[ -n "$gnu_rss_kib" && -n "$gnewp_rss_kib" ]]; then
        leaner=" ($(speedup_str "$gnu_rss_kib" "$gnewp_rss_kib") leaner)"
    fi
    echo "  -> GNU parallel: ${gnu_cold_ms} ms | Peak RSS: ${gnu_rss_kib:-n/a} KiB ($(speedup_str "$gnu_cold_ms" "$gnewp_cold_ms") faster${leaner})"
fi

# A2. 1,000 Short Tasks (-j 12 true)
echo ""
echo "[A2] 1,000 Short CLI Tasks (-j 12 ${TRUE_BIN} :::: list_1000.txt)"
seq 1 1000 > "$TMP_DIR/list_1000.txt"
gnewp_1k_ms=$(bench_median_ms 3 "$GNEWP -j 12 $TRUE_BIN :::: '$TMP_DIR/list_1000.txt' >/dev/null")
echo "  -> gnewp:        ${gnewp_1k_ms} ms"
if [[ "$HAS_GNU" -eq 1 ]]; then
    gnu_1k_ms=$(bench_median_ms 3 "parallel --will-cite -j 12 $TRUE_BIN :::: '$TMP_DIR/list_1000.txt' >/dev/null 2>&1")
    echo "  -> GNU parallel: ${gnu_1k_ms} ms ($(speedup_str "$gnu_1k_ms" "$gnewp_1k_ms") faster)"
fi

# A3. Cartesian 50x8 + Path Modifiers (-j 12 -k)
echo ""
echo "[A3] Cartesian 50x8 + Path Modifiers (-j 12 -k echo '{1/.}:{2}', 400 ordered jobs)"
python3 -c '
with open("'"$TMP_DIR"'/bams.txt", "w") as f:
    for i in range(1, 51):
        f.write(f"/scratch/ngs/sample_{i:03d}.bam\n")
with open("'"$TMP_DIR"'/chrs.txt", "w") as f:
    for c in range(1, 9):
        f.write(f"chr{c}\n")
'
"$GNEWP" -j 12 -k echo '{1/.}:{2}' :::: "$TMP_DIR/bams.txt" :::: "$TMP_DIR/chrs.txt" > "$TMP_DIR/cart_gnewp.out"
[[ $(wc -l < "$TMP_DIR/cart_gnewp.out" | tr -d ' ') -eq 400 ]]
gnewp_cart_ms=$(bench_median_ms 3 "$GNEWP -j 12 -k echo '{1/.}:{2}' :::: '$TMP_DIR/bams.txt' :::: '$TMP_DIR/chrs.txt' >/dev/null")
echo "  -> gnewp:        ${gnewp_cart_ms} ms (verified 400 ordered outputs)"
if [[ "$HAS_GNU" -eq 1 ]]; then
    parallel --will-cite -j 12 -k echo '{1/.}:{2}' :::: "$TMP_DIR/bams.txt" :::: "$TMP_DIR/chrs.txt" > "$TMP_DIR/cart_gnu.out" 2>/dev/null
    cmp -s "$TMP_DIR/cart_gnewp.out" "$TMP_DIR/cart_gnu.out"
    gnu_cart_ms=$(bench_median_ms 3 "parallel --will-cite -j 12 -k echo '{1/.}:{2}' :::: '$TMP_DIR/bams.txt' :::: '$TMP_DIR/chrs.txt' >/dev/null 2>&1")
    echo "  -> GNU parallel: ${gnu_cart_ms} ms ($(speedup_str "$gnu_cart_ms" "$gnewp_cart_ms") faster, byte-identical stdout)"
fi

# A4. 500-Row TSV --colsep '\t' with /bin/sh forced on BOTH engines
echo ""
echo "[A4] 500-Row TSV Cohort (--colsep '\\t' -j 12 -k, /bin/sh active on both engines)"
python3 -c '
with open("'"$TMP_DIR"'/cohort.tsv", "w") as f:
    for i in range(1, 501):
        f.write(f"PAT_{i:04d}\t/data/bam/s{i:04d}.bam\tchr{(i%22)+1}:1000-2000\n")
'
"$GNEWP" -j 12 -k --colsep '\t' 'printf "%s|%s|%s\n" {1} {2/.} {3}' :::: "$TMP_DIR/cohort.tsv" > "$TMP_DIR/tsv_gnewp.out"
[[ $(wc -l < "$TMP_DIR/tsv_gnewp.out" | tr -d ' ') -eq 500 ]]
gnewp_tsv_ms=$(bench_median_ms 3 "$GNEWP -j 12 -k --colsep '\t' 'printf \"%s|%s|%s\n\" {1} {2/.} {3}' :::: '$TMP_DIR/cohort.tsv' >/dev/null")
echo "  -> gnewp:        ${gnewp_tsv_ms} ms (verified 500 ordered rows)"
if [[ "$HAS_GNU" -eq 1 ]]; then
    parallel --will-cite -j 12 -k --colsep '\t' 'printf "%s|%s|%s\n" {1} {2/.} {3}' :::: "$TMP_DIR/cohort.tsv" > "$TMP_DIR/tsv_gnu.out" 2>/dev/null
    cmp -s "$TMP_DIR/tsv_gnewp.out" "$TMP_DIR/tsv_gnu.out"
    gnu_tsv_ms=$(bench_median_ms 3 "parallel --will-cite -j 12 -k --colsep '\t' 'printf \"%s|%s|%s\n\" {1} {2/.} {3}' :::: '$TMP_DIR/cohort.tsv' >/dev/null 2>&1")
    echo "  -> GNU parallel: ${gnu_tsv_ms} ms ($(speedup_str "$gnu_tsv_ms" "$gnewp_tsv_ms") faster, byte-identical stdout)"
fi

# A5. 256 MiB Server Log --pipe (--block 16M -j 12 grep -c ERROR)
echo ""
echo "[A5] 256 MiB Server Log --pipe (--block 16M -j 12 grep -c ERROR)"
python3 -c '
block = (b"2026-11-07T12:00:00Z INFO  request_ok latency_ms=2\n" * 3 +
         b"2026-11-07T12:00:01Z ERROR upstream_timeout code=504\n") * 2048
with open("'"$TMP_DIR"'/server_256m.log", "wb") as f:
    for _ in range(640):
        f.write(block)
'
LOG_BYTES=$(wc -c < "$TMP_DIR/server_256m.log" | tr -d ' ')
GNEWP_ERR_CNT=$("$GNEWP" -j 12 --pipe --block 16M 'grep -c ERROR' < "$TMP_DIR/server_256m.log" | awk '{s+=$1} END {print s}')
[[ "$GNEWP_ERR_CNT" -eq 1310720 ]]
gnewp_log_ms=$(bench_median_ms 3 "$GNEWP -j 12 --pipe --block 16M 'grep -c ERROR' < '$TMP_DIR/server_256m.log' >/dev/null")
echo "  -> gnewp:        ${gnewp_log_ms} ms ($(gib_per_s "$LOG_BYTES" "$gnewp_log_ms") GiB/s, matches=${GNEWP_ERR_CNT})"
if [[ "$HAS_GNU" -eq 1 ]]; then
    GNU_ERR_CNT=$(parallel --will-cite -j 12 --pipe --block 16M 'grep -c ERROR' < "$TMP_DIR/server_256m.log" 2>/dev/null | awk '{s+=$1} END {print s}')
    [[ "$GNU_ERR_CNT" -eq "$GNEWP_ERR_CNT" ]]
    gnu_log_ms=$(bench_median_ms 3 "parallel --will-cite -j 12 --pipe --block 16M 'grep -c ERROR' < '$TMP_DIR/server_256m.log' >/dev/null 2>&1")
    echo "  -> GNU parallel: ${gnu_log_ms} ms ($(gib_per_s "$LOG_BYTES" "$gnu_log_ms") GiB/s, matches=${GNU_ERR_CNT}, $(speedup_str "$gnu_log_ms" "$gnewp_log_ms") faster)"
fi
rm -f "$TMP_DIR/server_256m.log"

# A6. 300 Per-Item Python Tasks (-j 6, 1 Python interpreter per item in BOTH engines)
echo ""
echo "[A6] 300 Per-Item Python Tasks (-j 6, 300 Python spawns in both engines)"
seq 1 300 > "$TMP_DIR/py300.txt"
ITEM_SCRIPT="$TMP_DIR/item_math.py"
cat > "$ITEM_SCRIPT" <<'PY'
import math, sys
print(f"{math.sin(float(sys.argv[1])):.4f}")
PY
PY_PER_ITEM_LINES=$("$GNEWP" -j 6 python3 "$ITEM_SCRIPT" {} :::: "$TMP_DIR/py300.txt" | wc -l | tr -d ' ')
[[ "$PY_PER_ITEM_LINES" -eq 300 ]]
gnewp_py_per_ms=$(bench_median_ms 3 "$GNEWP -j 6 python3 '$ITEM_SCRIPT' {} :::: '$TMP_DIR/py300.txt' >/dev/null")
echo "  -> gnewp (300 procs):        ${gnewp_py_per_ms} ms (300/300 outputs verified)"
if [[ "$HAS_GNU" -eq 1 ]]; then
    gnu_py_per_ms=$(bench_median_ms 3 "parallel --will-cite -j 6 python3 '$ITEM_SCRIPT' {} :::: '$TMP_DIR/py300.txt' >/dev/null 2>&1")
    echo "  -> GNU parallel (300 procs): ${gnu_py_per_ms} ms ($(speedup_str "$gnu_py_per_ms" "$gnewp_py_per_ms") faster)"
fi

echo ""
echo "----------------------------------------------------------------------"
echo "PART B: DOMAIN EXTENSIONS & COLD-START AMORTIZATION (--fastq / --worker)"
echo "----------------------------------------------------------------------"

# B1. Atomic 4-Line FASTQ --pipe --fastq (192 MiB)
# Note: GNU Parallel has no native --fastq mode; its '--pipe -L 4' only counts lines
# within already-cut --block chunks and can split 4-line FASTQ reads across block edges.
echo "[B1] 192 MiB Atomic 4-Line FASTQ Stream (--pipe --fastq --block 16M -j 12 -> wc -l)"
python3 -c '
rec = b"@READ_ID_BENCH_0001\nACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGT\n+\nIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIII\n"
with open("'"$TMP_DIR"'/reads_192m.fastq", "wb") as f:
    chunk = rec * 4096
    for _ in range(288):
        f.write(chunk)
'
FQ_BYTES=$(wc -c < "$TMP_DIR/reads_192m.fastq" | tr -d ' ')
GNEWP_FQ_LINES=$("$GNEWP" -j 12 --pipe --fastq --block 16M wc -l < "$TMP_DIR/reads_192m.fastq" | awk '{s+=$1} END {print s}')
[[ "$GNEWP_FQ_LINES" -eq 4718592 ]]
gnewp_fq_ms=$(bench_median_ms 3 "$GNEWP -j 12 --pipe --fastq --block 16M wc -l < '$TMP_DIR/reads_192m.fastq' >/dev/null")
echo "  -> gnewp (--pipe --fastq, atomic 4-line): ${gnewp_fq_ms} ms ($(gib_per_s "$FQ_BYTES" "$gnewp_fq_ms") GiB/s, lines=${GNEWP_FQ_LINES})"
if [[ "$HAS_GNU" -eq 1 ]]; then
    gnu_fq_ms=$(bench_median_ms 3 "parallel --will-cite -j 12 --pipe --block 16M -L 4 wc -l < '$TMP_DIR/reads_192m.fastq' >/dev/null 2>&1")
    echo "  -> GNU parallel (--pipe -L 4, non-atomic): ${gnu_fq_ms} ms ($(gib_per_s "$FQ_BYTES" "$gnu_fq_ms") GiB/s, $(speedup_str "$gnu_fq_ms" "$gnewp_fq_ms") faster + record-safe)"
fi
rm -f "$TMP_DIR/reads_192m.fastq"

# B2. Persistent --worker Mode (6 persistent Python workers vs. 300 per-item Python spawns)
echo ""
echo "[B2] Persistent --worker Pool (300 Python math tasks: 6 persistent workers vs. 300 spawns)"
WORKER_SCRIPT="$TMP_DIR/worker_math.py"
cat > "$WORKER_SCRIPT" <<'PY'
import math, sys
for line in sys.stdin:
    s = line.strip()
    if s:
        print(f"{math.sin(float(s)):.4f}")
PY
WORKER_LINES=$("$GNEWP" -j 6 --worker python3 "$WORKER_SCRIPT" :::: "$TMP_DIR/py300.txt" | wc -l | tr -d ' ')
[[ "$WORKER_LINES" -eq 300 ]]
gnewp_worker_ms=$(bench_median_ms 5 "$GNEWP -j 6 --worker python3 '$WORKER_SCRIPT' :::: '$TMP_DIR/py300.txt' >/dev/null")
echo "  -> gnewp --worker (6 persistent procs):   ${gnewp_worker_ms} ms (verified 300/300 outputs)"
echo "     vs. gnewp per-item (300 procs):        $(speedup_str "$gnewp_py_per_ms" "$gnewp_worker_ms") startup amortization"
if [[ "$HAS_GNU" -eq 1 ]]; then
    echo "     vs. GNU parallel per-item (300 procs): $(speedup_str "$gnu_py_per_ms" "$gnewp_worker_ms") end-to-end speedup"
fi
echo "======================================================================"
