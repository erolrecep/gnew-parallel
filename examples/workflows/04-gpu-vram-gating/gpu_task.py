#!/usr/bin/env python3
"""Simulated GPU task printing assigned {gpu} and CUDA_VISIBLE_DEVICES."""
import os
import sys
import time

target = sys.argv[1]
gpu_arg = sys.argv[2]
cuda_env = os.environ.get("CUDA_VISIBLE_DEVICES", "UNSET")
time.sleep(0.05)
print(f"target={target} gpu={gpu_arg} cuda_visible_devices={cuda_env}")
