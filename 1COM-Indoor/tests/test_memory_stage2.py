#!/usr/bin/env python3
"""Run image-cache and ROM-resource host regressions for migration stage 2."""

import argparse
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    directory = Path(__file__).resolve().parent
    for suite in ("test_image_cache.py", "test_rom_resource.py"):
        command = [sys.executable, str(directory / suite)]
        if options.sanitize:
            command.append("--sanitize")
        subprocess.run(command, check=True)
    print("PASS all stage 2 host regressions")


if __name__ == "__main__":
    main()
