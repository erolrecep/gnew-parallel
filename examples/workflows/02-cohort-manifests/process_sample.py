#!/usr/bin/env python3
"""Simulated cohort sample processor with one-shot transient failure on PAT_0017."""
import os
import sys

patient_id, bam_stem, region, col30, fail_marker = sys.argv[1:6]
if patient_id == "PAT_0017" and os.path.exists(fail_marker):
    os.unlink(fail_marker)
    sys.stderr.write(f"transient storage preemption on {patient_id}\n")
    sys.exit(42)

print(f"{patient_id}|{bam_stem}|{region}|{col30}")
