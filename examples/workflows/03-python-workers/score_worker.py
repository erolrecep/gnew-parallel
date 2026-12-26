#!/usr/bin/env python3
"""Persistent --worker ligand scorer: ALWAYS read sys.stdin until EOF."""
import sys

for line in sys.stdin:
    s = line.rstrip("\n")
    if s:
        score = (s.count("C") * 12.011 + s.count("N") * 14.007 + s.count("O") * 15.999) + s.count("=") * 0.5
        print(f"{s}\t{score:.3f}", flush=True)
