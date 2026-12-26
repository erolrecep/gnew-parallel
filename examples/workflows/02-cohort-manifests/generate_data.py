#!/usr/bin/env python3
"""Generate a 40-row, 30-column tab-separated clinical/NGS cohort manifest."""
import sys

out_tsv = sys.argv[1]
with open(out_tsv, "w", encoding="ascii") as f:
    for i in range(1, 41):
        pid = f"PAT_{i:04d}"
        bam = f"/data/cohort/bams/sample_{i:04d}.sorted.bam"
        region = f"chr{(i % 22) + 1}:100000-200000"
        extras = [f"meta_{i:02d}_c{c:02d}" for c in range(4, 31)]
        f.write("\t".join([pid, bam, region] + extras) + "\n")

print(f"Generated 40 rows x 30 columns -> {out_tsv}")
