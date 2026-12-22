#!/usr/bin/env python3
"""Check the exact R13/R15 timing partition and thread-counter attribution."""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

from test_touch_frames import USAGE_COUNTERS, assignments, build_touch_replay, duration


def check(case, log):
    lines = log.splitlines()
    def rows(label):
        return [assignments(line) for line in lines if line.startswith(label)]
    observed, = rows("[HEADER_TEST] ")
    if case in ("unregistered", "reset"):
        assert not any(l.startswith("[PERF_R15]") for l in lines)
        assert int(observed["samples"]) == (0 if case == "unregistered" else 3)
        return
    summary, = rows("[PERF_R15] header ")
    pattern, = rows("[PERF_R13] pattern ")
    main, = rows("[PERF_R13] main ")
    phase_rows = rows("[PERF_R15] phase ")
    phases = {r["phase"]: r for r in phase_rows}
    assert len(phases) == len(phase_rows)
    assert all(r[k] == main[k] for r in (summary, pattern, *phase_rows) for k in ("callback_us", "index", "owner"))
    assert all(r["src"] == summary["src"] for r in phase_rows)
    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    assert all(begin < i < end for i,l in enumerate(lines) if l.startswith("[PERF_R15]"))
    units = dict(entry=2, dispatch=5, callback=25 if case == "nested" else 23, descriptor=7, signature=11)
    if case != "bad-signature":
        units["ihdr"] = 13
        if case != "bad-ihdr":
            units["validate"] = 0 if case == "bad-dimensions" else 4
    units["return"] = 3
    assert set(phases) == set(units)
    good = not case.startswith("bad-")
    assert summary["calls"] == summary["r13_header_n"] == pattern["header_n"] == summary["png"] == "1"
    assert int(summary["ok"]) == good and int(summary["callbacks"]) == 2 and int(summary["rejects"]) == 2 - good
    assert summary["last_ok_pc"] == (observed["png_pc"] if good else "0x0")
    if case == "no-wall":
        assert summary["longest_pc"] == "0x0" and duration(summary, "longest_cb_incl_probe") == (-1, -1)
    else:
        assert summary["longest_pc"] == observed["reject_pc" if case == "bad-signature" else "png_pc"]
    if good:
        image, = [r for r in rows("[PERF_R12] image ") if r["owner"] == main["owner"]]
        assert image["src"] == summary["src"] and image["asset"] == "exit_pressed"
        assert int(image["hits"]) == (case == "warm") and int(image["decode_n"]) == (case != "warm")
    samples = int(summary["samples"])
    assert samples == int(observed["samples"]) == 1 + sum(int(r["segments"]) for r in phase_rows)
    assert sum(units.values()) == int(observed["units"])
    errors = {"one-error", "first-error", "last-error"}
    assert int(summary["unavailable"]) == (samples if case == "unsupported" else int(case in errors))
    assert int(summary["regressions"]) == int(case == "rollback")

    def clocks(wall, cpu):
        return (-1 if case == "no-wall" else wall, -1 if case == "no-cpu" else cpu)
    for name, n in units.items():
        assert duration(phases[name], "elapsed") == clocks(100*n, 10*n), name
    expected = sum(units.values())
    assert duration(summary, "probe") == clocks(7*samples, 2*samples)
    assert duration(summary, "total") == duration(pattern, "header") == clocks(
        100*expected + 7*samples, 10*expected + 2*samples)
    for field, weight in zip(USAGE_COUNTERS, (3, 7, 1, 2, 4, 5)):
        bad_counter = case == "rollback" and field == "minflt"
        total_unknown = case in ("unsupported", "first-error", "last-error") or bad_counter
        assert int(summary[field]) == (-1 if total_unknown else weight*expected), field
        for name, n in units.items():
            value = int(phases[name][field])
            if (case == "unsupported" or (case == "first-error" and name == "entry") or
                    (case == "last-error" and name == "return") or
                    ((case == "one-error" or bad_counter) and name in ("dispatch", "callback"))):
                assert value == -1, (name, field, value)
            else:
                assert value == weight*n, (name, field, value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    fixture = Path(__file__).resolve().with_suffix(".c")
    src = fixture.parents[1] / "src"
    with tempfile.TemporaryDirectory(prefix="monitor-header-usage-") as scratch:
        temp = Path(scratch)
        wrap = ("getrusage", "clock_gettime", "memcmp", "_lv_ll_get_head", "lv_img_decoder_get_info",
                "monitor_button_pattern_info", "monitor_header_png", "monitor_button_image_scope_current")
        binary = build_touch_replay(fixture, src, temp, True, args.sanitize,
                                    ["-fno-builtin-memcmp", *["-Wl,--wrap=" + name for name in wrap]])
        original = (temp / "rom.bin").resolve()
        rom = original.read_bytes()
        match = re.search(rb"^#define\s+ROM_RES_MONITOR_HOLDUP_FOCUS_PNG\s+(0x[0-9a-fA-F]+)\b",
                          (src / "layout/resource/rom.h").read_bytes(), re.M)
        assert match, "pressed icon missing from ROM resource table"
        offset = int(match[1], 16)
        assert rom[offset:offset+8] == b"\x89PNG\r\n\x1a\n" and rom[offset+12:offset+16] == b"IHDR"
        cases = ("cold", "warm", "nested", "unsupported", "one-error", "first-error", "last-error", "rollback", "no-cpu", "no-wall",
                 "bad-signature", "bad-ihdr", "bad-dimensions", "reset", "unregistered")
        for case in cases:
            image = temp / "rom.bin"
            image.unlink()
            if case.startswith("bad-"):
                data = bytearray(rom)
                if case == "bad-signature": data[offset] = 0
                elif case == "bad-ihdr": data[offset+12] = 0
                else: data[offset+16:offset+20] = bytes(4)
                image.write_bytes(data)
            else:
                image.symlink_to(original)
            run = subprocess.run([binary, case], cwd=temp, text=True, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, timeout=12)
            try:
                run.check_returncode()
                check(case, run.stdout)
            except (AssertionError, ValueError, subprocess.CalledProcessError):
                print(run.stdout)
                raise
            print("PASS header accounting", case)
        print(f"PASS exact header accounting ({len(cases)} cases)")


if __name__ == "__main__":
    main()
