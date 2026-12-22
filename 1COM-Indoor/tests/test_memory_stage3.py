#!/usr/bin/env python3
"""Run host regressions for stage 3 recording-index paging and integration."""

import argparse
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    directory = Path(__file__).resolve().parent
    for suite in ("test_record_index.py", "test_filelist_paging.py",
                  "test_record_selection.py"):
        command = [sys.executable, str(directory / suite)]
        if options.sanitize:
            command.append("--sanitize")
        subprocess.run(command, check=True)
    print("PASS all stage 3 host regressions")


if __name__ == "__main__":
    main()

