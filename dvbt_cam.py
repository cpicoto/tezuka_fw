#!/usr/bin/env python3
"""Root-level launcher for Tezuka LibreSDR USB Webcam Studio (delegates to sw/dvbt_cam.py)."""
import os
import runpy
import sys

ROOT_DIR = os.path.dirname(os.path.abspath(__file__))
TARGET = os.path.join(ROOT_DIR, "sw", "dvbt_cam.py")

if __name__ == "__main__":
    sys.argv[0] = TARGET
    runpy.run_path(TARGET, run_name="__main__")
