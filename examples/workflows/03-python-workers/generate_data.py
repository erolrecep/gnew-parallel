#!/usr/bin/env python3
"""Generate 80 synthetic SMILES-like ligands and a 24-item length-skewed batch."""
import os
import sys

out_dir = sys.argv[1] if len(sys.argv) > 1 else "."
os.makedirs(out_dir, exist_ok=True)

lig_path = os.path.join(out_dir, "ligands_80.txt")
fragments = ["C1=CC=CC=C1", "CC(=O)O", "CCN(CC)CC", "c1ccncc1", "O=C(N)C"]
with open(lig_path, "w", encoding="ascii") as f:
    for i in range(80):
        smiles = fragments[i % len(fragments)] + "C" * ((i % 6) + 1) + ("O" if i % 3 == 0 else "N")
        f.write(smiles + "\n")

skew_path = os.path.join(out_dir, "skewed_24.txt")
with open(skew_path, "w", encoding="ascii") as f:
    for i in range(24):
        if i in (0, 4, 8, 12):
            f.write(("A" if i % 8 == 0 else "G") * 4096 + "\n")
        else:
            f.write(f"short{i:02d}\n")

print(f"Generated 80 ligands -> {lig_path}")
print(f"Generated 24 skewed items (4x 4096 B + 20x 7 B) -> {skew_path}")
