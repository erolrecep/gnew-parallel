#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
GNEWP="${GNEWP:-$REPO_ROOT/bin/gnewp}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gnewp_wf_05.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

# 1. Inspect host silicon, SIMD HAL, caches, topology, and reactor
"$GNEWP" --probe > "$WORK_DIR/probe.txt"
grep -q "RCRE 2.7.0" "$WORK_DIR/probe.txt" || { echo "FAIL: unexpected RCRE version in --probe" >&2; exit 1; }
grep -q "SIMD HAL:" "$WORK_DIR/probe.txt" || { echo "FAIL: missing SIMD HAL in --probe" >&2; exit 1; }
cat "$WORK_DIR/probe.txt"

# 2. Run 16 Monte Carlo pi tasks on P-cores with JSON audit + Perfetto trace
"$GNEWP" -j 4 --cores=perf -k \
    --audit=json --profile "$WORK_DIR/mc_trace.json" \
    python3 "$SCRIPT_DIR/mc_pi.py" --seed {} --samples 15000 \
    ::: $(seq 1 16) > "$WORK_DIR/mc.out" 2> "$WORK_DIR/audit.json"

python3 -c '
import json, sys
vals = [float(line.split()[1]) for line in open(sys.argv[1]) if line.strip()]
assert len(vals) == 16, f"expected 16 pi estimates, got {len(vals)}"
mean_pi = sum(vals) / len(vals)
assert 3.0 <= mean_pi <= 3.3, f"pi estimate out of bounds: {mean_pi}"

audit = json.load(open(sys.argv[2]))
assert audit["summary"]["jobs_completed"] == 16, audit
trace = json.load(open(sys.argv[3]))
events = trace if isinstance(trace, list) else trace.get("traceEvents", [])
assert len(events) > 0, "empty trace"
cls = audit["classification"]
eff = audit["metrics"]["cpu_efficiency_pct"]
rss = audit["metrics"]["peak_rss_bytes"]
ntrace = len(events)
print(f"Monte Carlo verified: 16/16 tasks, mean_pi={mean_pi:.6f}")
print(f"Audit: {cls} | CPU eff={eff:.1f}% | Peak RSS={rss} B")
print(f"Perfetto trace events: {ntrace}")
' "$WORK_DIR/mc.out" "$WORK_DIR/audit.json" "$WORK_DIR/mc_trace.json"

# 3. Background NUL-delimited (-0) checksum sweep on Efficiency cores (--cores=eff)
mkdir -p "$WORK_DIR/data"
for i in $(seq 1 8); do
    printf "payload-%02d\n" "$i" > "$WORK_DIR/data/item_${i}.dat"
done
find "$WORK_DIR/data" -type f -name '*.dat' -print0 \
    | "$GNEWP" -0 -j 4 --cores=eff -k cksum > "$WORK_DIR/cksum.out"
ck_lines=$(wc -l < "$WORK_DIR/cksum.out" | tr -d ' ')
[[ "$ck_lines" -eq 8 ]] || { echo "FAIL: expected 8 checksums, got $ck_lines" >&2; exit 1; }
echo "E-core NUL-delimited sweep verified: ${ck_lines}/8 checksums"
