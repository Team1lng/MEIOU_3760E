#!/usr/bin/env python3
"""Exercise a first direct tap using the production monitor clock, button and PNG cache."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_monitor_exit_ui import function
from test_touch_frames import assignments, check_header_trace, duration


def monitor_fixture(src):
    monitor = (src / "layout/layout_monitor.c").read_text()
    home = (src / "layout/layout_home.c").read_text()
    enter = function(monitor, r"static void LAYOUT_ENETER_FUNC\(monitor\)")
    quit_fn = function(monitor, r"static void LAYOUT_QUIT_FUNC\(monitor\)")
    head = function(monitor, r"static void monitor_2_head_create\(")
    assert enter.index("monitor_2_head_create();") < enter.index("monitor_hand_up_btn_create(module_coordinate[HAND_MODULE])")
    # Retain the actual per-page registration, clock callback and cancellation,
    # leaving the vendor media/device operations out of the host executable.
    registration = head[head.index("if (monitor_time_ptask != NULL)"):
                        head.index("lv_task_ready(monitor_time_ptask);") + len("lv_task_ready(monitor_time_ptask);")]
    clear = quit_fn[quit_fn.index("#if MEIOU_MONITOR_EXIT_PREWARM"):quit_fn.index("#endif") + len("#endif")]
    delete = quit_fn[quit_fn.index("if (monitor_time_ptask != NULL)"):quit_fn.index("if (monitor_timer_ptask != NULL)")]
    return "\n".join((
        function(home, r"lv_obj_t \*home_btn_create_1\("),
        monitor[monitor.index("#ifndef MEIOU_MONITOR_EXIT_PREWARM"):monitor.index("static void monitor_time_task(")],
        function(monitor, r"static void monitor_time_task\("),
        function(monitor, r"static void monitor_hand_up_btn_create\("),
        "static void start_monitor_clock(lv_obj_t *time_label) {\n" + registration + "\n}",
        "static void leave_monitor_clock(void) {\n" + clear + "\n" + delete + "\n}",
    ))


def check(name, output, control, quiet):
    check_header_trace(output, not quiet and name != "other")
    lines = output.splitlines()
    def rows(label):
        return [assignments(line) for line in lines if line.startswith(label)]
    stats, = rows("[WARM_TEST] ")
    print(name, "warm/click decodes", stats["warm_decodes"], stats["click_decodes"], "pixels", stats["pixels"])
    assert stats["pixels"] == "364a2603", "pressed pixels differ from the unprimed control"
    if quiet or name == "other":
        assert not any(line.startswith("[PERF_R14]") for line in lines)
        return
    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    assert all(begin < i < end for i,l in enumerate(lines) if l.startswith("[PERF_R14]"))
    warm, = rows("[PERF_R14] exit_prewarm ")
    first, = rows("[PERF_R14] first_control ")
    main, = rows("[PERF_R13] main ")
    pattern, = rows("[PERF_R13] pattern ")
    image, = [r for r in rows("[PERF_R12] image ") if r["asset"] == "exit_pressed"]
    assert all(r["callback_us"] == main["callback_us"] for r in (warm, first, image, pattern))
    assert image["index"] == main["index"] == pattern["index"] and image["owner"] == main["owner"]
    assert image["decode_n"] == image["misses"] == stats["click_decodes"] and image["failures"] == "0"
    assert int(image["hits"]) + int(image["misses"]) == int(pattern["header_n"]) == 1
    assert duration(main, "core") == duration(image, "total") and int(main["core_n"]) == 1
    assert first["id"] == ("8" if name == "early" else "3")
    assert first["down_event_us"] == stats["first_down"] and first["up_event_us"] == stats["first_up"]
    for side in ("down", "up"):
        delay = int(first[side + "_delay_us"])
        if name == "realtime":
            assert first["clock"] == "realtime" and delay == -1
        else:
            assert first["clock"] == "monotonic" and delay >= 0
            assert delay == int(first[side + "_dispatch_us"]) - int(first[side + "_event_us"])
    result = -1 if control or name in ("early", "changed-mode") else int(name not in ("decode-failure", "low-memory", "cache-unavailable"))
    assert int(warm["ready"]) == result
    if name != "realtime" or result != -1:
        assert warm["monitor_flip_us"] == stats["flip"]
    if result == -1:
        assert warm["start_us"] == warm["end_us"] == "-1" and duration(warm, "warm") == (-1, -1)
    else:
        assert int(stats["flip"]) <= int(warm["start_us"]) <= int(warm["end_us"])
        assert min(duration(warm, "warm")) >= 0
    if name == "overlap" and not control:
        assert int(warm["start_us"]) <= int(first["down_event_us"]) <= int(warm["end_us"]) <= int(first["down_dispatch_us"])
        assert int(first["down_delay_us"]) >= 4800
    if name in ("normal", "overlap"):
        print("  first tap", image["asset"], "hits", image["hits"], "header", pattern["header"],
              "warm", warm["warm"], "first control", first["id"], "down/up delay", first["down_delay_us"], first["up_delay_us"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--control", action="store_true", help="disable only the prewarm for an A/B comparison")
    parser.add_argument("--quiet", action="store_true", help="build with PERF_TRACE_VERBOSE=0")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    fixture = Path(__file__).resolve().with_suffix(".c")
    src = fixture.parents[1] / "src"
    with tempfile.TemporaryDirectory(prefix="monitor-exit-prewarm-") as scratch:
        temp = Path(scratch)
        (temp / "rom.bin").symlink_to(src / "layout/resource/rom.bin")
        (temp / "monitor_prewarm_fixture.inc").write_text(monitor_fixture(src))
        binary = temp / "replay"
        flags = [f"-DPERF_TRACE_VERBOSE={int(not args.quiet)}"]
        if args.control:
            flags.append("-DMEIOU_MONITOR_EXIT_PREWARM=0")
        if args.sanitize:
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie", "-no-pie"]
        wrapped = ["open", "read", "__read_chk", "ioctl", "lodepng_decode32", "lv_mem_monitor"]
        if not args.quiet:
            wrapped += ["printf", "__printf_chk"]
        cmd = [os.getenv("HOST_CC", "cc"), "-std=gnu11", "-g", "-O1", "-ffunction-sections", "-fdata-sections",
               "-DLV_LVGL_H_INCLUDE_SIMPLE", '-DROM_BIN_PATH="rom.bin"', '-DROM_BIN_TEMP_PATH="fallback-rom.bin"',
               "-I" + str(src / "lvgl"), "-I" + str(src), "-I" + str(temp), *flags, fixture,
               src / "lv_drivers/lv_port_indev.c", src / "lv_drivers/monitor_refresh_trace.c",
               src / "lv_drivers/monitor_button_draw_trace.c", src / "api/png_lib/lv_png.c", src / "api/png_lib/lodepng.c",
               *sorted((src / "lvgl/src").glob("*/*.c")), "-Wl,--gc-sections",
               *["-Wl,--wrap=" + f for f in wrapped], "-pthread", "-lm", "-o", binary]
        subprocess.run(cmd, check=True, cwd=temp)
        cases = ("normal", "queued", "overlap", "early", "reentry", "other", "changed-mode", "nonbutton", "decode-failure", "low-memory",
                 "cache-unavailable", "evicted", "realtime")
        for name in cases:
            run = subprocess.run([binary, name], cwd=temp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 text=True, timeout=12)
            try:
                run.check_returncode()
                check(name, run.stdout, args.control, args.quiet)
            except (AssertionError, ValueError, subprocess.CalledProcessError):
                print(run.stdout)
                raise
        print(f"PASS first direct exit ({len(cases)} cases, control={args.control}, quiet={args.quiet})")


if __name__ == "__main__":
    main()
