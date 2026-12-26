#!/usr/bin/env python3
"""Generate deterministic synthetic FASTQ (20,000 reads) and FASTA (500 contigs)."""
import os
import sys

out_dir = sys.argv[1] if len(sys.argv) > 1 else "."
os.makedirs(out_dir, exist_ok=True)

fq_path = os.path.join(out_dir, "cohort_reads.fastq")
fa_path = os.path.join(out_dir, "contigs.fasta")

bases = "ACGT"
num_reads = 20000
with open(fq_path, "w", encoding="ascii") as fq:
    for i in range(num_reads):
        rlen = 60 + (i * 13) % 61  # Variable length: 60..120 bp
        seq = "".join(bases[(i + j * 3) % 4] if (i % 5 != 0) else ("G" if j % 2 == 0 else "C") for j in range(rlen))
        qual_ch = "I" if (i % 4 != 0) else "5"  # 75% Q40 (pass Q30), 25% Q20
        qual = qual_ch * rlen
        fq.write(f"@READ_{i + 1:06d} len={rlen}\n{seq}\n+\n{qual}\n")

num_contigs = 500
with open(fa_path, "w", encoding="ascii") as fa:
    for i in range(num_contigs):
        fa.write(f">contig_{i + 1:04d} length=240\n")
        for line_idx in range(4):
            pat = bases[(i + line_idx) % 4] * 15 + bases[(i + line_idx + 1) % 4] * 15
            fa.write((pat * 2) + "\n")

print(f"Generated {num_reads} FASTQ reads -> {fq_path}")
print(f"Generated {num_contigs} FASTA contigs -> {fa_path}")
