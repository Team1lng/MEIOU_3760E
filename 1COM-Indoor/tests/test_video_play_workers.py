#!/usr/bin/env python3
"""Exercise playback worker startup, unwind, lease return and UI notifications."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    includes = ("include/anyka", "include/api", "lvgl", "api/video", "api/queue",
                "api/common", "api/network", "api/audio", "include/tuya", "api/filelist")
    with tempfile.TemporaryDirectory(prefix="meiou-playback-") as temporary:
        binary = Path(temporary) / "playback"
        args = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g", "-fno-common",
                "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE", "-pthread",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
        args.extend("-I" + str(root / "src" / name) for name in includes)
        if options.sanitize:
            args.extend(("-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"))
        subprocess.run([*args, str(root / "tests/test_video_play_workers.c"),
                        str(root / "src/api/queue/queue.c"), "-o", str(binary)], check=True)
        for case in ("output", "owner-failure", "frame-failure", "feed-failure", "audio-failure",
                     "audio-open-failure", "release-failure", "release-last-send", "cancel-first", "cancel-start",
                     "size-jpeg-limit", "size-jpeg-above", "size-h264-limit", "size-h264-above",
                     "packet-oom", "short-packet"):
            subprocess.run([binary, case], check=True, timeout=8)
            print(f"PASS playback {case}", flush=True)


if __name__ == "__main__":
    main()
