#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
GNEWP="${GNEWP:-$REPO_ROOT/bin/gnewp}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gnewp_wf_01.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

python3 "$SCRIPT_DIR/generate_data.py" "$WORK_DIR"

# 1. Atomic 4-line FASTQ streaming with JSON resource audit
"$GNEWP" -j 4 --pipe --fastq --block 256K --audit=json \
    python3 "$SCRIPT_DIR/qc_worker.py" \
    < "$WORK_DIR/cohort_reads.fastq" \
    > "$WORK_DIR/qc.out" \
    2> "$WORK_DIR/audit.json"

read -r total_reads passed_q30 gc_bases total_bases < <(
    awk '{r+=$1; p+=$2; g+=$3; t+=$4} END {print r+0, p+0, g+0, t+0}' "$WORK_DIR/qc.out"
)
[[ "$total_reads" -eq 20000 ]] || { echo "FAIL: expected 20000 reads, got $total_reads" >&2; exit 1; }
[[ "$passed_q30" -eq 15000 ]] || { echo "FAIL: expected 15000 Q30+ reads, got $passed_q30" >&2; exit 1; }

python3 -c '
import json, sys
with open(sys.argv[1]) as f:
    d = json.load(f)
assert "classification" in d, "missing classification in audit JSON"
cls = d["classification"]
eff = d["metrics"]["cpu_efficiency_pct"]
print(f"Audit classification: {cls} | CPU eff: {eff:.1f}%")
' "$WORK_DIR/audit.json"

# 2. Atomic multi-line FASTA streaming (cuts strictly on "\n>")
fasta_cnt=$("$GNEWP" -j 4 --pipe --fasta --block 64K grep -c '^>' < "$WORK_DIR/contigs.fasta" | awk '{s+=$1} END {print s+0}')
[[ "$fasta_cnt" -eq 500 ]] || { echo "FAIL: expected 500 FASTA contigs, got $fasta_cnt" >&2; exit 1; }

gc_pct=$(python3 -c "print(f'{($gc_bases / $total_bases) * 100.0:.2f}')")
echo "FASTQ verified: reads=${total_reads} passed_q30=${passed_q30} gc=${gc_pct}% (0 split records)"
echo "FASTA verified: contigs=${fasta_cnt}"
