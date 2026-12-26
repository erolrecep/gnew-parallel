#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
GNEWP="${GNEWP:-$REPO_ROOT/bin/gnewp}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gnewp_wf_03.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

python3 "$SCRIPT_DIR/generate_data.py" "$WORK_DIR"

# Part A: Compare per-item Python (80 spawns + advisory tip) vs persistent --worker (4 spawns)
t_item=$(python3 -c '
import subprocess, sys, time
gnewp, script, infile, outf, errf = sys.argv[1:]
t0 = time.perf_counter()
with open(outf, "wb") as o, open(errf, "wb") as e:
    subprocess.check_call([gnewp, "-j", "4", "python3", script, "{}", "::::", infile], stdout=o, stderr=e)
print(f"{(time.perf_counter() - t0) * 1000.0:.1f}")
' "$GNEWP" "$SCRIPT_DIR/score_item.py" "$WORK_DIR/ligands_80.txt" "$WORK_DIR/item.out" "$WORK_DIR/item.err")

grep -q "gnewp: tip:" "$WORK_DIR/item.err" || {
    echo "FAIL: expected 'gnewp: tip:' advisory for 80 per-item python3 invocations" >&2; exit 1;
}

t_worker=$(python3 -c '
import subprocess, sys, time
gnewp, script, infile, outf = sys.argv[1:]
t0 = time.perf_counter()
with open(outf, "wb") as o:
    subprocess.check_call([gnewp, "-j", "4", "--worker", "python3", script, "::::", infile], stdout=o)
print(f"{(time.perf_counter() - t0) * 1000.0:.1f}")
' "$GNEWP" "$SCRIPT_DIR/score_worker.py" "$WORK_DIR/ligands_80.txt" "$WORK_DIR/worker.out")

sort "$WORK_DIR/item.out" > "$WORK_DIR/item.sorted"
sort "$WORK_DIR/worker.out" > "$WORK_DIR/worker.sorted"
cmp -s "$WORK_DIR/item.sorted" "$WORK_DIR/worker.sorted" || {
    echo "FAIL: per-item and --worker outputs differ" >&2; exit 1;
}
speedup=$(python3 -c 'import sys; print(f"{float(sys.argv[1]) / float(sys.argv[2]):.1f}x")' "$t_item" "$t_worker")
echo "Part A: 80/80 exact parity | per-item=${t_item} ms -> --worker=${t_worker} ms (${speedup} faster)"
echo "Advisory captured: $(cat "$WORK_DIR/item.err")"

# Part B: Verify LPT descending bin-packing distributes 4 skewed 4096 B items 1-per-worker
cat > "$WORK_DIR/byte_count.py" <<'PY'
import sys
print(len(sys.stdin.buffer.read()))
PY
"$GNEWP" -j 4 --worker python3 "$WORK_DIR/byte_count.py" :::: "$WORK_DIR/skewed_24.txt" > "$WORK_DIR/skew.out"
python3 -c '
import sys
sizes = [int(x.strip()) for x in open(sys.argv[1]) if x.strip()]
assert len(sizes) == 4, f"expected 4 workers, got {sizes}"
assert all(s >= 4096 for s in sizes), f"LPT imbalance detected: {sizes}"
print(f"Part B: LPT skewed balance verified -> worker bytes = {sizes}")
' "$WORK_DIR/skew.out"

# Part C: Verify FIONREAD EOF handshake catches an early-exiting worker
cat > "$WORK_DIR/buggy_worker.py" <<'PY'
import sys, time
sys.stdin.readline()
time.sleep(0.05)
sys.exit(0)
PY
set +e
"$GNEWP" -j 2 --worker python3 "$WORK_DIR/buggy_worker.py" :::: "$WORK_DIR/ligands_80.txt" > /dev/null 2> "$WORK_DIR/buggy.err"
bug_rc=$?
set -e
[[ "$bug_rc" -ne 0 ]] || { echo "FAIL: early-exiting worker should have failed loudly" >&2; exit 1; }
grep -q "exited before draining stdin" "$WORK_DIR/buggy.err" || {
    echo "FAIL: missing unread-stdin diagnostic" >&2; exit 1;
}
echo "Part C: FIONREAD EOF guard caught early-exiting worker (rc=${bug_rc})"
