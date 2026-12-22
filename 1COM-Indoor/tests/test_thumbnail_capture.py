#!/usr/bin/env python3
"""Exercise the real thumbnail and JPEG capture code with host SDK fixtures."""

import argparse
import os
import shutil
from pathlib import Path
import subprocess
import tempfile


SUITES = {
    "test_media_thumb": (
        "shutdown-gate", "session-only", "jpeg-only", "h264-only", "mixed", "open-failure",
        "thread-failure", "drain-timeout", "close-lock", "playback-lease",
        "load-jpeg-short-reads", "load-jpeg-eof", "load-jpeg-allocation", "load-jpeg-large",
        "load-jpeg-send-stall", "load-jpeg-send-error", "load-jpeg-send-bad-count",
        "load-jpeg-send-partial",
        "load-jpeg-draw-failure", "load-jpeg-release-failure", "load-jpeg-oversize",
        "load-jpeg-no-frame", "load-avi-delayed",
        "load-avi-draw-failure", "load-avi-no-frame", "load-avi-short",
        "load-avi-allocation", "load-avi-scan-timeout", "load-avi-oversize", "load-avi-find-keyframe",
    ),
    "test_avi_load": (
        "avi-audio-index-allocation", "avi-truncated-header", "avi-fd-parse-failure",
        "avi-large-sequential", "avi-extra-track", "avi-rebuild-index",
        "avi-playback-large-index", "avi-playback-low-memory", "avi-playback-large-header",
    ),
    "test_jpeg_capture_raw": (
        "capture-before-first-frame", "capture-after-clear", "capture-after-tde-error",
        "capture-success",
    ),
    "test_jpeg_record": (
        "record-success", "record-missing-frame", "record-vanishing-frame",
        "record-open-failure", "record-invalid-handle", "record-encode-failure",
        "record-empty-stream", "record-write-failure", "record-sync-failure",
        "record-thread-failure", "record-cancel", "indexed-rollback",
        "push-success", "push-missing-frame", "push-open-failure",
        "push-encode-failure", "push-thread-failure",
    ),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    include_dirs = ("src/include/anyka", "src/include/api", "src/include/tuya", "src/lvgl",
                    "src/api/queue", "src/api/audio", "src/api/common", "src/api/network",
                    "src/api/wlan")
    failed = []
    with tempfile.TemporaryDirectory(prefix="meiou-thumbnail-test-") as temporary:
        working = Path(temporary)
        for suite, cases in SUITES.items():
            compiler = [os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
                        "-ffunction-sections", "-fdata-sections", "-DLV_LVGL_H_INCLUDE_SIMPLE",
                        "-D_GNU_SOURCE", *(f"-I{root / field}" for field in include_dirs)]
            if options.sanitize:
                compiler.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                                 "-fno-sanitize-recover=all", "-fno-pie", "-no-pie"])
            binary = working / suite
            sources = [root / "tests" / f"{suite}.c"]
            if suite == "test_avi_load":
                sources.append(root / "src/api/video/avilib.c")
                compiler.append("-Wl,--wrap=fopen")
            elif suite == "test_jpeg_capture_raw":
                sources.extend(root / "src/api/video" / name
                               for name in ("jpeg_record.c", "video_raw_queue.c"))
            subprocess.run([*compiler, *sources,
                            "-Wl,--gc-sections", "-pthread", "-o", str(binary)], check=True)
            for case in cases:
                case_dir = working / case
                case_dir.mkdir()
                if case in ("load-jpeg-large", "avi-large-sequential") or case.startswith("avi-playback-"):
                    resource = root / "src/layout/resource/玛斯菲UI/bg3.jpg"
                    filename = "test.JPG" if case == "load-jpeg-large" else "source.jpg"
                    shutil.copy2(resource, case_dir / filename)
                result = subprocess.run([str(binary), case], cwd=case_dir, timeout=10)
                if result.returncode != 0:
                    failed.append(f"{suite}/{case}")
    for test in failed:
        print(f"FAIL {test}")
    count = sum(map(len, SUITES.values()))
    print(f"{count - len(failed)}/{count} thumbnail and JPEG capture scenarios passed")
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
