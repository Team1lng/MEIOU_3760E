#!/usr/bin/env python3
"""Test the production ROM accessors using real temporary files and mappings."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    scenarios = [
        "size-first", "primary", "fallback", "missing-retry", "empty-retry",
        "directory", "fifo-retry", "too-large", "open-failure", "stat-failure", "map-failure",
        "advice-failure", "replace", "concurrent",
    ]
    with tempfile.TemporaryDirectory(prefix="meiou-rom-test-") as name:
        temporary = Path(name)
        binary = temporary / "test_rom_resource"
        command = [
            os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g", "-Wall",
            "-ffunction-sections", "-fdata-sections", "-DLV_LVGL_H_INCLUDE_SIMPLE",
            "-D_GNU_SOURCE", str(root / "tests/test_rom_resource.c"),
            "-Wl,--gc-sections", "-pthread", "-o", str(binary),
        ]
        if options.sanitize:
            command.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
        subprocess.run(command, check=True)
        for scenario in scenarios:
            directory = temporary / scenario
            directory.mkdir()
            subprocess.run([str(binary), scenario], cwd=directory, check=True, timeout=10)
    print(f"PASS ROM resource suite ({len(scenarios)} scenarios)")


if __name__ == "__main__":
    main()
