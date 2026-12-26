#!/usr/bin/env python3
"""Stream 4-line FASTQ records from stdin and verify record atomicity + QC metrics."""
import sys

lines = sys.stdin.readlines()
if len(lines) % 4 != 0:
    sys.stderr.write(f"ERROR: split FASTQ record detected ({len(lines)} lines not divisible by 4)\n")
    sys.exit(2)

reads = 0
passed_q30 = 0
gc_bases = 0
total_bases = 0

for i in range(0, len(lines), 4):
    header, seq, plus, qual = lines[i], lines[i + 1].rstrip("\n"), lines[i + 2], lines[i + 3].rstrip("\n")
    if not header.startswith("@") or not plus.startswith("+"):
        sys.stderr.write(f"ERROR: malformed FASTQ boundary at line {i + 1}: {header!r} / {plus!r}\n")
        sys.exit(3)
    reads += 1
    total_bases += len(seq)
    gc_bases += seq.count("G") + seq.count("C")
    if qual and (sum(ord(c) - 33 for c in qual) / len(qual)) >= 30.0:
        passed_q30 += 1

print(f"{reads} {passed_q30} {gc_bases} {total_bases}")
