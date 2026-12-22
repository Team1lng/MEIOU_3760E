#!/usr/bin/env python3
"""Exercise decoder entry points with a page-based first-fit 16 MiB DMA pool."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

CASES = ("playback-first", "monitor-first", "repeat", "monitor-alloc", "monitor-map",
         "thumbnail-alloc", "thumbnail-map")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    options = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    includes = ("include/anyka", "include/api", "include/tuya", "lvgl", "api/video",
                "api/audio", "api/queue", "api/common", "api/network", "api/wlan")
    with tempfile.TemporaryDirectory(prefix="meiou-dma-order-") as temporary:
        binary = Path(temporary) / "dma-order"
        args = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g",
                "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE", "-pthread",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
        args.extend("-I" + str(root / "src" / path) for path in includes)
        if options.sanitize:
            args.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"))
        sources = ("src/api/video/video_decode.c", "src/api/video/media_thumb.c",
                   "src/api/video/video_raw_queue.c", "src/api/queue/ring_buffer.c",
                   "tests/test_video_dma_order.c")
        args.extend(str(root / path) for path in sources)
        subprocess.run([*args, "-o", str(binary)], check=True)
        for case in options.cases or CASES:
            if case not in CASES:
                parser.error(f"unknown test case {case}")
            subprocess.run([str(binary), case], check=True, timeout=8)


if __name__ == "__main__":
    main()
