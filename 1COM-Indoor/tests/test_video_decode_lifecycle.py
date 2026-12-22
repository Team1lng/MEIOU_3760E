#!/usr/bin/env python3
"""Host fault injection for the production Anyka decoder and its packet queue."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

CASES = ("shutdown-gate", "stop-request", "sdk-open", "sdk-clear", "thread-1", "thread-2", "queue-oom",
         "scratch-oom", "condition", "invalid-input", "reset", "close-stall",
         "bad-count", "send-error", "closing", "display", "ring-wrap",
         "parallel", "pause", "no-progress", "draining-input", "close-error", "invalid-frame",
         "publish-reset", "publish-clear", "publish-pause", "fetch-reset", "fetch-clear", "fetch-pause",
         "control-drain-reset", "control-drain-clear", "control-drain-pause", "capture-lifecycle",
         "pause-waiting-reader")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    options = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    include_dirs = ("include/anyka", "include/api", "include/tuya", "lvgl",
                    "api/queue", "api/video", "api/audio", "api/common",
                    "api/network", "api/wlan")
    with tempfile.TemporaryDirectory(prefix="meiou-decoder-test-") as temporary:
        binary = Path(temporary) / "decoder-test"
        args = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g",
                "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE", "-pthread",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
        args.extend("-I" + str(root / "src" / path) for path in include_dirs)
        if options.sanitize:
            args.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"))
        args.extend((str(root / "src/api/video/video_decode.c"),
                     str(root / "src/api/video/video_raw_queue.c"),
                     str(root / "src/api/queue/ring_buffer.c"),
                     str(root / "tests/test_video_decode_lifecycle.c"), "-o", str(binary)))
        subprocess.run(args, check=True)
        for case in options.cases or CASES:
            if case not in CASES:
                parser.error(f"unknown test case {case}")
            subprocess.run([binary, case], check=True, timeout=5)
            print(f"PASS decoder {case}", flush=True)


if __name__ == "__main__":
    main()
