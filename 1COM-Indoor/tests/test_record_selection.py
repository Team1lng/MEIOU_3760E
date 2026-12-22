#!/usr/bin/env python3
"""Compile real record UI handlers and exercise selection against the real index."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


CASES = (
    "page-order", "row-after-delete", "row-after-append", "open-after-delete",
    "remount", "delete-after-delete", "delete-after-remount", "cache-copy",
    "readonly", "alarm-readonly", "mark-error",
    "mark-refresh", "durability", "wrap", "navigation-stale", "last-page",
    "page-failure", "lookup-failure", "missing-file", "display-lookup-failure",
    "thumbnail-failure", "full-delete-error", "empty", "max-pages",
    "photo-metadata-stale", "video-metadata-stale",
    "dialog-page-eio", "dialog-page-enodev", "dialog-alarm-eio",
    "dialog-alarm-euclean", "dialog-photo-eio", "dialog-video-eio",
    "dialog-mixed", "dialog-exit-list", "dialog-exit-photo", "dialog-exit-video",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    options = parser.parse_args()
    if set(options.cases) - set(CASES):
        parser.error("unknown scenario")
    root = Path(__file__).resolve().parent.parent
    failures = []
    with tempfile.TemporaryDirectory(prefix="meiou-record-selection-") as name:
        directory = Path(name)
        # Exercise the production helper's ownership and shared-callback contract.
        source = (root / "src/layout/layout_define.c").read_bytes()
        start = source.index(b"lv_obj_t *prompt_window = NULL;")
        end = source.index(b"\n#include <sys/socket.h>", start)
        (directory / "record_prompt_helper.inc").write_bytes(source[start:end])
        common = [
            os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
            "-fcommon", "-ffunction-sections", "-fdata-sections", "-D_GNU_SOURCE",
            "-DSDCARD_PARTITION", '-DAPP_DEFAULT_PATH="./flash/"',
            "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-parameter",
            "-I", str(directory),
        ]
        for path in (
            "include/api", "include/anyka", "include/tuya", "include/freetype",
            "api/network", "api/tcp_network", "layout", "api/freetype",
            "tuya_batch_production_sdk/xls", "lvgl",
        ):
            common += ["-I", str(root / "src" / path)]
        # Production memory limits exclude sanitizer runtime instrumentation.
        production = common.copy()
        if options.sanitize:
            common += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                       "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"]
        objects = []
        for mode in ("LIST", "PHOTO", "VIDEO"):
            obj = directory / f"ui-{mode.lower()}.o"
            subprocess.run(common + [f"-DTEST_RECORD_{mode}", "-c",
                                    str(root / "tests/test_record_selection.c"),
                                    "-o", str(obj)], check=True)
            objects.append(str(obj))
        binary = directory / "record-selection"
        subprocess.run(common + objects + [str(root / "src/api/filelist/record_index.c"),
                                          "-Wl,--gc-sections", "-pthread",
                                          "-o", str(binary)], check=True)
        for case in options.cases or CASES:
            case_directory = directory / case
            for path in ("sd/call_record", "sd/alarm_record"):
                (case_directory / path).mkdir(parents=True)
            try:
                result = subprocess.run([str(binary), case], cwd=case_directory,
                                        timeout=8, capture_output=True, text=True)
                print(result.stdout, end="", flush=True)
                print(result.stderr, end="", flush=True)
                if result.returncode:
                    failures.append(f"{case} ({result.returncode})")
            except subprocess.TimeoutExpired:
                failures.append(f"{case} (timeout)")
        static_total, largest_frame = 0, 0
        for unit in ("file_list", "photo", "video"):
            obj = directory / f"production-{unit}.o"
            subprocess.run(production + ["-fstack-usage", "-c",
                                    str(root / "src/layout" / f"layout_{unit}.c"),
                                    "-o", str(obj)], check=True)
            sizes = subprocess.check_output(["size", str(obj)], text=True).splitlines()[1].split()
            static_total += int(sizes[1]) + int(sizes[2])
            frames = [int(line.split("\t")[1])
                      for line in obj.with_suffix(".su").read_text().splitlines()]
            largest_frame = max(largest_frame, max(frames, default=0))
        assert static_total < 16 * 1024, static_total
        assert largest_frame < 8 * 1024, largest_frame
        print(f"Production UI: {static_total} static bytes; largest host stack frame {largest_frame} bytes",
              flush=True)
    if failures:
        raise SystemExit("FAIL record-selection scenarios: " + ", ".join(failures))
    print(f"PASS all {len(options.cases or CASES)} record-selection scenarios", flush=True)


if __name__ == "__main__":
    main()
