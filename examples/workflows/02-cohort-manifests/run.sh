#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
GNEWP="${GNEWP:-$REPO_ROOT/bin/gnewp}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gnewp_wf_02.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

python3 "$SCRIPT_DIR/generate_data.py" "$WORK_DIR/manifest.tsv"
touch "$WORK_DIR/fail_17.flag"

# Pass 1: run 40x30 TSV manifest with strict ordering (-k) and --joblog; PAT_0017 fails once with exit 42
set +e
"$GNEWP" -j 4 -k --colsep '\t' --joblog "$WORK_DIR/cohort.log" \
    python3 "$SCRIPT_DIR/process_sample.py" {1} {2/.} {3} {30} "$WORK_DIR/fail_17.flag" \
    :::: "$WORK_DIR/manifest.tsv" > "$WORK_DIR/run1.out" 2> "$WORK_DIR/run1.err"
rc1=$?
set -e
[[ "$rc1" -eq 1 ]] || { echo "FAIL: expected exit code 1 (1 failed job), got $rc1" >&2; exit 1; }

# Verify GNU-compatible 9-column TSV joblog recorded Seq 17 Exitval=42
jl_lines=$(wc -l < "$WORK_DIR/cohort.log" | tr -d ' ')
[[ "$jl_lines" -eq 41 ]] || { echo "FAIL: expected 41 joblog lines (header + 40), got $jl_lines" >&2; exit 1; }
seq17_exit=$(awk -F'\t' '$1=="17" {print $7}' "$WORK_DIR/cohort.log")
[[ "$seq17_exit" -eq 42 ]] || { echo "FAIL: expected Seq 17 Exitval=42, got '$seq17_exit'" >&2; exit 1; }

# Verify Pass 1 preserved strict PAT_0001..PAT_0040 order (minus PAT_0017)
run1_lines=$(wc -l < "$WORK_DIR/run1.out" | tr -d ' ')
[[ "$run1_lines" -eq 39 ]] || { echo "FAIL: expected 39 Pass 1 output lines, got $run1_lines" >&2; exit 1; }
python3 -c '
import sys
rows = [line.strip().split("|")[0] for line in open(sys.argv[1])]
expected = [f"PAT_{i:04d}" for i in range(1, 41) if i != 17]
assert rows == expected, f"ordering mismatch: first diff"
' "$WORK_DIR/run1.out"

# Pass 2: --resume-failed re-executes ONLY PAT_0017
"$GNEWP" -j 4 -k --colsep '\t' --joblog "$WORK_DIR/cohort.log" --resume-failed \
    python3 "$SCRIPT_DIR/process_sample.py" {1} {2/.} {3} {30} "$WORK_DIR/fail_17.flag" \
    :::: "$WORK_DIR/manifest.tsv" > "$WORK_DIR/run2.out"

run2_lines=$(wc -l < "$WORK_DIR/run2.out" | tr -d ' ')
[[ "$run2_lines" -eq 1 ]] || { echo "FAIL: expected exactly 1 recovered row, got $run2_lines" >&2; exit 1; }
recovered=$(cat "$WORK_DIR/run2.out")
[[ "$recovered" == "PAT_0017|sample_0017.sorted|chr18:100000-200000|meta_17_c30" ]] || {
    echo "FAIL: unexpected recovered row: $recovered" >&2; exit 1;
}

echo "Pass 1: 39/40 succeeded in strict -k order (Seq 17 exited 42, logged in 9-col TSV)"
echo "Pass 2 (--resume-failed): recovered ONLY -> $recovered"
