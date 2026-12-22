#!/usr/bin/env python3
"""Host regression tests for raw video ownership and planar/semi-planar fills."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

CASES = ("lazy", "source", "retry", "publish", "lock", "fill-planar",
         "fill-nv", "fill-all", "fill-clip", "fill-errors", "raw-color", "shared-scratch",
         "frame-guard", "playback", "capture")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    options = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    include_dirs = ("include/anyka", "include/api", "lvgl", "api/video",
                    "api/queue", "api/common", "api/network", "api/audio", "include/tuya")
    with tempfile.TemporaryDirectory(prefix="meiou-raw-test-") as directory:
        binary = Path(directory) / "raw-test"
        args = [os.environ.get("HOST_CC","cc"), "-std=gnu11", "-O1", "-g",
                "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE", "-pthread",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
        args.extend("-I"+str(root/"src"/p) for p in include_dirs)
        if options.sanitize:
            args.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"))
        args.extend((str(root/"src/api/video/video_raw_queue.c"),
                     str(root/"tests/test_video_raw_queue.c"), "-Wl,--wrap=gettimeofday", "-o", str(binary)))
        subprocess.run(args, check=True)
        for case in options.cases or CASES:
            if case not in CASES:
                parser.error(f"unknown test case {case}")
            subprocess.run([binary, case], check=True, timeout=5)
            print(f"PASS raw {case}", flush=True)


if __name__ == "__main__":
    main()
