#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
GNEWP="./bin/gnewp"

echo "======================================================================"
echo "⚡ GNew Parallel (C23 + RCRE) vs. Perl GNU Parallel Benchmark"
echo "======================================================================"
"$GNEWP" --version
if command -v parallel >/dev/null 2>&1; then
    parallel --version | head -n 1
    HAS_GNU=1
else
    echo "(Perl GNU parallel not found in PATH — running GNew Parallel solo)"
    HAS_GNU=0
fi
echo "----------------------------------------------------------------------"

now_ms() {
    python3 -c 'import time; print(int(time.perf_counter() * 1000))'
}

# 1. Process Spawn & Shell-Bypass Throughput (400 short tasks)
echo "[1/3] Short-Task Orchestration (400 tasks, -j 8: /usr/bin/true)"
ARGS=$(seq 1 400)

t0=$(now_ms)
printf "%s\n" "$ARGS" | "$GNEWP" -j 8 /usr/bin/true >/dev/null
t1=$(now_ms)
gnewp_spawn_ms=$((t1 - t0))
echo "  -> GNew Parallel (posix_spawnp shell-bypass): ${gnewp_spawn_ms} ms"

if [[ "$HAS_GNU" -eq 1 ]]; then
    t0=$(now_ms)
    printf "%s\n" "$ARGS" | parallel --will-cite -j 8 /usr/bin/true >/dev/null 2>&1
    t1=$(now_ms)
    gnu_spawn_ms=$((t1 - t0))
    echo "  -> Perl GNU Parallel:                         ${gnu_spawn_ms} ms"
fi

# 2. SIMD --pipe FASTQ Stream Splitting (128 MiB synthetic FASTQ)
echo ""
echo "[2/3] --pipe Stream Splitting (128 MiB FASTQ, --block 8M, -j 8 -> wc -l)"
TMP_FQ="/tmp/gnewp_bench_128m.fastq"
python3 -c '
rec = b"@READ_ID_BENCHMARK_0001\nACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGTACGT\n+\nIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIII\n"
with open("/tmp/gnewp_bench_128m.fastq", "wb") as f:
    chunk = rec * 4096
    for _ in range(192):
        f.write(chunk)
'
FQ_BYTES=$(wc -c < "$TMP_FQ" | tr -d ' ')

t0=$(now_ms)
GNEWP_LINES=$("$GNEWP" -j 8 --pipe --fastq --block 8M wc -l < "$TMP_FQ" | awk '{s+=$1} END {print s}')
t1=$(now_ms)
gnewp_pipe_ms=$((t1 - t0))
echo "  -> GNew Parallel (NEON/AVX2 + mmap):          ${gnewp_pipe_ms} ms (lines=${GNEWP_LINES})"

if [[ "$HAS_GNU" -eq 1 ]]; then
    t0=$(now_ms)
    GNU_LINES=$(parallel --will-cite -j 8 --pipe --block 8M -L 4 wc -l < "$TMP_FQ" 2>/dev/null | awk '{s+=$1} END {print s}')
    t1=$(now_ms)
    gnu_pipe_ms=$((t1 - t0))
    echo "  -> Perl GNU Parallel (--pipe -L 4):           ${gnu_pipe_ms} ms (lines=${GNU_LINES})"
fi
rm -f "$TMP_FQ"

# 3. Persistent --worker Mode vs Per-Task Interpreter Startup (200 Python tasks)
echo ""
echo "[3/3] Persistent Worker Mode (200 Python evaluations, -j 4)"
ITEMS=$(seq 1 200)

t0=$(now_ms)
printf "%s\n" "$ITEMS" | "$GNEWP" -j 4 --worker 'python3 -c "import sys; [print(int(x)*2) for x in sys.stdin]"' >/dev/null
t1=$(now_ms)
worker_ms=$((t1 - t0))
echo "  -> GNew Parallel (--worker persistent pool):  ${worker_ms} ms"

if [[ "$HAS_GNU" -eq 1 ]]; then
    t0=$(now_ms)
    printf "%s\n" "$ITEMS" | parallel --will-cite -j 4 'python3 -c "print({}*2)"' >/dev/null 2>&1
    t1=$(now_ms)
    per_item_ms=$((t1 - t0))
    echo "  -> Perl GNU Parallel (1 Python proc / item):  ${per_item_ms} ms"
fi
echo "======================================================================"
