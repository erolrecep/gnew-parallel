#!/usr/bin/env python3
"""Generate 6 synthetic folding/inference targets."""
import sys

out_txt = sys.argv[1]
with open(out_txt, "w", encoding="ascii") as f:
    for i in range(1, 7):
        f.write(f"target_{i:02d}\n")

print(f"Generated 6 GPU targets -> {out_txt}")
