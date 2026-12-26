#!/usr/bin/env python3
"""Per-item ligand descriptor scorer (spawns one Python process per ligand)."""
import sys

s = sys.argv[1]
score = (s.count("C") * 12.011 + s.count("N") * 14.007 + s.count("O") * 15.999) + s.count("=") * 0.5
print(f"{s}\t{score:.3f}")
