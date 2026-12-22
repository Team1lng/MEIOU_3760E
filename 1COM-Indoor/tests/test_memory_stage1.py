#!/usr/bin/env python3
"""Host regression tests for the first stage of the 64MiB migration.

These execute production code with simulated Anyka hardware boundaries.
They do not measure target CPU time, video frame rate or real DMA usage.
Run from any directory: python3 /path/to/1COM-Indoor/tests/test_memory_stage1.py
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--trace", action="store_true", help="replay first-frame and GUI timing diagnostics")
    options = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    include_dirs = [
        "src/include/anyka", "src/include/api", "src/include/tuya", "src/lvgl",
        "src/api/queue", "src/api/audio", "src/api/common", "src/api/network", "src/api/wlan",
    ]
    suites = [
        ("test_display_memory.c", ["draw-buffer", "chunk-copy", "full-refresh", "layout-flip", "success", "open-failure",
                                   "send-failure", "send-stall", "frame-timeout", "dma-failure", "wall-heap-failure", "copy-failure",
                                   "composition", "wall-frames", "native-layouts", "monochrome-rom", "video-direct", "init-failures"]),
        ("test_media_thumb.c", ["session-only", "jpeg-only", "h264-only", "mixed", "open-failure", "thread-failure",
                              "drain-timeout", "close-lock"]),
        ("test_video_play_decoder.c", [None]),
    ]
    with tempfile.TemporaryDirectory(prefix="meiou-memory-test-") as temporary:
        for filename, cases in suites:
            executable = Path(temporary) / Path(filename).stem
            command = [os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
                       "-ffunction-sections", "-fdata-sections", "-Wno-unused-result",
                       "-DLV_LVGL_H_INCLUDE_SIMPLE", "-D_GNU_SOURCE"]
            if options.trace and filename == "test_display_memory.c":
                command.append("-DPERF_TRACE_VERBOSE=1")
                cases.extend(["frame-timing", "gui-copy-timing", "gui-ready-timing",
                              "gui-worker-wait", "gui-history-limits"])
            command.extend("-I" + str(root / path) for path in include_dirs)
            command.extend([str(root / "tests" / filename), "-Wl,--gc-sections", "-pthread", "-o", str(executable)])
            if options.sanitize:
                command.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
            subprocess.run(command, check=True)
            for case in cases:
                args = [str(executable)] + ([case] if case else [])
                if case == "frame-timing":
                    out = subprocess.check_output(args, cwd=temporary, timeout=10, text=True)
                    before, batches = out.split("FIRST_R9_SUBMISSION\n")
                    after, concurrent = batches.split("R9_OVERLAPPING_WORKER\n")
                    assert "[PERF_R9]" not in before and after.count("[PERF_R9]") == 2, out
                    assert "render callback_us=900 enter_us=1000 refresh_us=1100 flush_us=1400" in after
                    assert "wait_refresh=100/5 draw_flush=300/25" in after
                    assert "fb callback_us=900 worker_start_us=1500 submit_us=1540" in after
                    assert "flush_to_gui_us=100 callback_to_submit_us=640" in after
                    assert "prepare_put=30/3 put=10/1" in after
                    assert concurrent.count("[PERF_R9]") == 2
                    times = {k: int(v) for k, v in re.findall(r"(\w+_us)=(-?\d+)", concurrent)}
                    assert 0 < times["wake_us"] <= times["worker_start_us"] <= times["flush_us"]
                    assert times["flush_us"] <= times["submit_us"] and times["flush_to_gui_us"] >= 0
                    print(out, end="")
                    continue
                subprocess.run(args, check=True, timeout=10, cwd=temporary)
    rtsp = [sys.executable, str(root / "tests/test_rtsp_client.py")]
    if options.sanitize:
        rtsp.append("--sanitize")
    subprocess.run(rtsp, check=True)
    print(f"PASS all stage 1 host regressions ({sum(len(cases) for _, cases in suites)} C scenarios + RTSP suite)")


if __name__ == "__main__":
    main()
