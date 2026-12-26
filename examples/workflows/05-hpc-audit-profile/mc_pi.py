#!/usr/bin/env python3
"""Deterministic Monte Carlo pi estimator (pure stdlib)."""
import argparse
import random

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, required=True)
parser.add_argument("--samples", type=int, default=15000)
args = parser.parse_args()

rng = random.Random(args.seed)
inside = 0
for _ in range(args.samples):
    x = rng.random()
    y = rng.random()
    if x * x + y * y <= 1.0:
        inside += 1

pi_est = 4.0 * inside / args.samples
print(f"{args.seed} {pi_est:.6f}")
