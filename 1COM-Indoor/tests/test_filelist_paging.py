#!/usr/bin/env python3
"""Compile the actual file-list implementation with host-only vendor boundaries."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    options = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    scenarios = options.cases or ["tuya-live-ready", "fsinfo-fast", "fsinfo-retry", "fsinfo-fallback",
        "hotplug-space", "hotplug-space-eject", "hotplug-space-error", "hotplug-small", "hotplug-invalid",
        "background-scan", "hotplug-scan", "hotplug-legacy", "hotplug-removed", "allocation", "api-contract", "reject-format", "unlink-error", "lifecycle-hooks",
        "creation", "text-duplicates", "creation-errors", "create-access-error", "rollover", "all-locked", "rollover-failure", "bulk-partial", "bulk-transient-unlink", "bulk-nonmatching", "bulk-storage", "readonly", "low-space-ties", "low-space-batch", "low-space-errors", "lifecycle-reopen", "video-cleanup", "video-durability", "photo-async", "small-categories",
        "tail-delete", "bad-path", "name-exhaustion", "corrupt-sync", "mount-outcomes", "task-eject", "format-fail-mount", "format-request-handoff", "format-busy-request", "format-completion-request", "concurrent-capacity", "delete-busy-queue", "bulk-unindexed-full-card",
        "format-1", "format-2", "format-3", "format-11", "format-12", "format-13"]
    failures = []
    with tempfile.TemporaryDirectory(prefix="meiou-filelist-test-") as name:
        directory = Path(name)
        binary = directory / "test_filelist_paging"
        command = [
            os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
            "-ffunction-sections", "-fdata-sections", "-D_GNU_SOURCE",
            "-DSDCARD_PARTITION", '-DAPP_DEFAULT_PATH="./flash/"',
            "-Wno-format", "-I", str(root / "src/include/api"),
            "-I", str(root / "src/include/anyka"),
            "-I", str(root / "src/api/network"),
            "-I", str(root / "src/api/wlan"),
            "-I", str(root / "src/api/video"),
            str(root / "tests/test_filelist_paging.c"),
            "-Wl,--gc-sections", "-pthread", "-o", str(binary),
        ]
        if options.sanitize:
            command.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"])
        subprocess.run(command, check=True)
        for scenario in scenarios:
            case = directory / scenario
            for path in ("sd/call_record", "sd/msg_record", "sd/motion_record",
                         "sd/alarm_record", "sd/music", "sd/picture", "sd/photo",
                         "sd/video", "sd/media", "sd0", "sd2", "flash/photo", "mounts/tf", "mounts/tf2"):
                (case / path).mkdir(parents=True, exist_ok=True)
            environment = os.environ.copy()
            if options.sanitize:
                environment["ASAN_OPTIONS"] = "detect_leaks=0"
            result = subprocess.run([str(binary), scenario], cwd=case, env=environment,
                                    capture_output=True, text=True, timeout=60)
            if result.returncode:
                print(result.stdout, end="")
                print(result.stderr, end="")
            else:
                for line in result.stderr.splitlines():
                    if line.startswith("file-list startup allocation:"):
                        print(line)
                print("PASS file-list " + scenario)
            if result.returncode:
                failures.append(scenario)
    if failures:
        raise SystemExit("FAIL file-list scenarios: " + ", ".join(failures))
    print(f"PASS file-list suite ({len(scenarios)} scenarios)")


if __name__ == "__main__":
    main()

