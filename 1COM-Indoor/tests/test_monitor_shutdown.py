#!/usr/bin/env python3
"""Run production monitor shutdown with blocked SDK, cloud, recorder and audio."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

CASES = ("persistent", "idle-poll", "blocked-codec", "blocked-cloud", "recording", "input", "output",
         "duplicate", "offline", "create-failure", "close-failure", "no-decoder",
         "queued-audio", "cancel-audio", "wrong-channel-audio", "network", "rtsp")


def check_trace(case, output):
    lines = [line for line in output.splitlines() if line.startswith(("[PERF_R4]", "[PERF_R5]"))]
    if case == "persistent":
        assert sum(line.startswith("[PERF_R4] shutdown request ") for line in lines) == 2, lines
        return
    if case == "idle-poll":
        assert not lines, lines
        return

    assert lines[0].startswith("[PERF_R4] shutdown request "), lines
    assert lines[1].startswith("[PERF_R4] shutdown diagnostics "), lines
    units = "(wall_us/thread_cpu_us; -1=unavailable): "
    enqueue = "[PERF_R5] shutdown enqueue " + units
    worker = "[PERF_R5] shutdown worker " + units
    started = "create_rc=0 detach_rc=0 claim_lock=200/20 create=40000/5000 detach=7000/700"
    expected = [enqueue + "enqueue_lock=200/20"]
    if case == "create-failure":
        failed = "create_rc=-1 detach_rc=skipped claim_lock=200/20 create=40000/5000 requeue=1200/120"
        expected += [worker + "attempt=initial " + failed,
                     worker + "attempt=retry " + failed,
                     worker + "attempt=retry " + started]
        assert lines[0].endswith("worker=43600/5360"), lines
    else:
        expected.append(worker + "attempt=initial " + started)
        assert lines[0].endswith("worker=49400/5940"), lines
    assert lines[2:] == expected, lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    includes = ("include/anyka", "include/api", "include/tuya", "api/audio", "api/common",
                "api/video", "api/network", "api/wlan", "api/queue", "lvgl")
    cc = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g", "-pthread",
          "-DDHCP_IPCAMERA", "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE",
          "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
    cc += ["-I" + str(root / "src" / inc) for inc in includes]
    if args.sanitize:
        cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
    with tempfile.TemporaryDirectory(prefix="meiou-shutdown-") as tmp:
        binary = Path(tmp) / "shutdown"
        subprocess.run(cc + [str(root / "tests/test_monitor_shutdown.c"), "-o", str(binary)], check=True)
        for case in CASES:
            result = subprocess.run([str(binary), case], check=True, timeout=5,
                                    stdout=subprocess.PIPE, text=True)
            print(result.stdout, end="", flush=True)
            check_trace(case, result.stdout)
            print("PASS", case, flush=True)
    print(f"{len(CASES)}/{len(CASES)} monitor shutdown scenarios passed")


if __name__ == "__main__":
    main()
