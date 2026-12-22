#!/usr/bin/env python3
"""Replay evdev touch frames through the production LVGL input path on host."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


DRAW_CASES = ("trace-draw-cold", "trace-draw-warm", "trace-draw-background", "trace-draw-mixed", "trace-draw-capacity")
MAIN_CASES = ("trace-main-themed", "trace-main-header-failure", "trace-main-repeat")
CASES = (
    "queued-tap", "board-batches", "partial-frame", "held-drag", "gsl-slot-deltas",
    "gsl-separate-slots", "key-buttons", "double-tap", "bounded-burst", "dropped-frame",
    "dropped-release", "dropped-key-release", "pressure-only-overrun", "contact-across-flip",
    "late-delivery-across-flip", "realtime-empty-read-flip",
    "trace-exit", "trace-key-exit", "trace-unpaired",
    "trace-held", "trace-disabled", "trace-overflow", "trace-cancelled",
    "trace-refresh", "trace-refresh-none", "trace-refresh-empty", "trace-refresh-capacity",
    "trace-refresh-unrelated", "trace-refresh-cancelled", *DRAW_CASES, *MAIN_CASES, "trace-slide-into-exit",
)

TOUCH_TRACE = re.compile(
    r"\[PERF_DIAG\] touch read abs48=(\d+) st=([01]) x=(\d+) y=(\d+) "
    r"poll_gap_us=-?\d+ read_us=-?\d+ mono_us=\d+"
)

EXIT_TRACES = {
    "trace-exit": ("abs48", "monotonic", (1040000, 1060000), (2, 1), True),
    "trace-key-exit": ("btn_touch", "realtime", (1700000000000000, 1700000000020000), (1, 1), True),
    "trace-held": ("abs48", "monotonic", (1000000, 1080000), (1, 2), False),
    "trace-overflow": ("abs48", "monotonic", (1000000, 1540000), (1, 1), False),
    "trace-refresh": ("abs48", "monotonic", (1000000, 1020000), (1, 2), False),
    "trace-refresh-cancelled": ("abs48", "monotonic", (1080000, 1100000), (1, 1), False),
    **{case: ("abs48", "monotonic", (1000000, 1020000), (1, 2), False)
       for case in ("trace-draw-cold", "trace-draw-warm")},
    **{case: ("abs48", "monotonic", (1000000, 1020000), (1, 1), False)
       for case in ("trace-refresh-none", "trace-refresh-empty", "trace-refresh-capacity",
                    "trace-refresh-unrelated", "trace-draw-background", "trace-draw-mixed", "trace-draw-capacity", *MAIN_CASES)},
}

SPAN_KINDS = ("press", "input", "read", "move", "steady", "empty", "partial", "task", "gap")
COUNTED_KINDS = ("move", "steady", "empty", "partial", "task")
SPAN_PREFIX = 24
WINDOW_TRACE = re.compile(
    r"\[PERF_R10\] window callback_us=(?P<callback_us>\d+) start_us=(?P<start_us>\d+) "
    r"press_return_us=(?P<press_return_us>\d+) end_us=(?P<end_us>\d+) \(wall_us/thread_cpu_us\)"
    + "".join(rf" {kind}=(?P<{kind}>\d+/\d+)" for kind in ("total", *SPAN_KINDS))
    + r" spans=(?P<spans>\d+) omitted=(?P<omitted>\d+)"
    + "".join(rf" {kind}_n=(?P<{kind}_n>\d+)" for kind in COUNTED_KINDS)
)
SPAN_TRACE = re.compile(
    r"\[PERF_R10\] span callback_us=(?P<callback_us>\d+) index=(?P<index>\d+) "
    rf"kind=(?P<kind>{'|'.join(SPAN_KINDS)}) "
    r"start_us=(?P<start_us>\d+) end_us=(?P<end_us>\d+) elapsed=(?P<elapsed>\d+/\d+) "
    r"pc=(?P<pc>0x[0-9a-f]+) x=(?P<x>-?\d+) y=(?P<y>-?\d+)"
)


def assignments(line):
    return dict(re.findall(r"(\w+)=([^ ]+)", line))


def check_trace(case, output, enabled):
    lines = [line for line in output.splitlines() if line.startswith("[PERF_DIAG] touch read")]
    if not enabled or case in ("key-buttons", "dropped-key-release", "trace-key-exit"):
        return not lines
    matches = [TOUCH_TRACE.fullmatch(line) for line in lines]
    if not matches or not all(matches):
        return False
    if case == "queued-tap":
        return [m.groups() for m in matches] == [
            ("1", "1", "855", "522"), ("1", "0", "856", "523"),
        ]
    return True


def check_exit_trace(case, output, enabled):
    lines = [line for line in output.splitlines() if line.startswith("[PERF_R9] touch ")]
    expected = EXIT_TRACES.get(case)
    if not enabled or expected is None:
        return not lines
    if len(lines) != 2:
        return False

    source, clock, event_times, part_counts, down_again = expected
    rows = [assignments(line) for line in lines]
    try:
        if rows[0]["callback_us"] != rows[1]["callback_us"]:
            return False
        for row, edge, event_us, parts in zip(rows, ("down", "up"), event_times, part_counts):
            if (row["edge"], row["source"], row["clock"]) != (edge, source, clock):
                return False
            if int(row["event_us"]) != event_us or int(row["parts"]) != parts:
                return False
            time_names = ("read_start_us", "edge_read_us", "read_end_us", "delivery_us", "lvgl_us", "callback_us")
            times = [int(row[name]) for name in time_names]
            if times != sorted(times) or times[0] <= 0:
                return False
            kernel_to_read = int(row["kernel_to_read_us"])
            kernel_to_callback = int(row["kernel_to_callback_us"])
            if clock == "realtime":
                if (kernel_to_read, kernel_to_callback) != (-1, -1):
                    return False
                if row["type_log"] != "0/0" or row["diag_log"] != "0/0":
                    return False
            elif kernel_to_read != times[1] - event_us or kernel_to_callback != times[-1] - event_us:
                return False
            for name in (
                "read", "apply_state", "type_log", "touch_log", "diag_log",
                "poll", "return", "return_to_lvgl", "lvgl",
            ):
                if not re.fullmatch(r"\d+/\d+", row[name]):
                    return False
            if any(int(row[name].split("/")[0]) < 2000 for name in ("apply_state", "touch_log")):
                return False
            if source == "abs48":
                type_wall = int(row["type_log"].split("/")[0])
                if type_wall < 2000 or int(row["read"].split("/")[0]) < type_wall:
                    return False
                if int(row["diag_log"].split("/")[0]) < 2000:
                    return False
        down_poll = ("1", "1", "1") if down_again else ("0", "0", "0")
        return (
            [tuple(row[name] for name in ("poll_rc", "poll_revents", "poll_again")) for row in rows]
            == [down_poll, ("0", "0", "0")]
            and rows[0]["to_callback"] == "-1/-1"
            and re.fullmatch(r"\d+/\d+", rows[1]["to_callback"])
        )
    except (KeyError, ValueError):
        return False


def duration(row, field):
    return tuple(map(int, row[field].split("/")))


def check_held_trace(case, output, enabled):
    lines = output.splitlines()
    r10_lines = [line for line in lines if line.startswith("[PERF_R10]")]
    if not enabled or case not in EXIT_TRACES:
        assert not r10_lines, "unexpected R10 held-window diagnostics"
        return

    windows = [line for line in r10_lines if line.startswith("[PERF_R10] window ")]
    assert len(windows) == 1, f"expected one R10 held window, got {len(windows)}"
    match = WINDOW_TRACE.fullmatch(windows[0])
    assert match, "malformed R10 window"
    window = match.groupdict()

    spans = []
    for line in r10_lines:
        if line != windows[0]:
            match = SPAN_TRACE.fullmatch(line)
            assert match, f"malformed R10 span {line}"
            spans.append(match.groupdict())
    down, up = [assignments(line) for line in lines if line.startswith("[PERF_R9] touch ")]
    start, press_return, end, callback = (
        int(window[name]) for name in ("start_us", "press_return_us", "end_us", "callback_us")
    )
    assert 0 < start <= press_return <= end <= callback, "R10 window timestamps out of order"
    assert start == int(down["lvgl_us"]), "R10 start differs from R9 down dispatch"
    assert end == int(up["edge_read_us"]), "R10 end differs from R9 up read"
    assert window["callback_us"] == down["callback_us"] == up["callback_us"], "R10 paired to a different callback"

    wall, cpu = duration(window, "total")
    # Endpoints, duration, and category sums are independently truncated to us.
    assert 0 <= end - start - wall <= 1, "R10 total differs from its endpoint duration"
    for unit, total in enumerate((wall, cpu)):
        parts = sum(duration(window, kind)[unit] for kind in SPAN_KINDS)
        assert 0 <= total - parts < len(SPAN_KINDS), "R10 categories overlap or leave time unaccounted"

    count = int(window["spans"])
    omitted = int(window["omitted"])
    assert count > 0 and len(spans) == min(count, SPAN_PREFIX + 1), "R10 span retention is incorrect"
    assert omitted == count - len(spans), "R10 omitted count is incorrect"
    indexes = [int(span["index"]) for span in spans]
    assert indexes[:SPAN_PREFIX] == list(range(min(count, SPAN_PREFIX))), "R10 lost a span in the retained prefix"
    assert indexes == sorted(set(indexes)) and indexes[-1] < count, "R10 span indexes out of order"

    prev_end = start
    prev_index = -1
    by_kind = {kind: [] for kind in SPAN_KINDS}
    for index, span in zip(indexes, spans):
        span_start, span_end = int(span["start_us"]), int(span["end_us"])
        assert span["callback_us"] == window["callback_us"], "R10 span callback does not match its window"
        assert prev_end <= span_start <= span_end <= end, "R10 spans overlap or exceed the window"
        if index == prev_index + 1:
            assert prev_end == span_start, "consecutive R10 spans leave a gap in the window"
        assert 0 <= span_end - span_start - duration(span, "elapsed")[0] <= 1, "R10 span wall time differs from its endpoints"
        by_kind[span["kind"]].append(span)
        prev_end = span_end
        prev_index = index
    assert spans[0]["kind"] == "press", "R10 window does not begin with press dispatch"
    assert int(spans[0]["end_us"]) == press_return, "R10 press span does not end on callback return"
    if not omitted:
        assert prev_end == end and spans[-1]["kind"] == "read", "R10 spans do not end at the up read"

    for kind, rows in by_kind.items():
        for unit, total in enumerate(duration(window, kind)):
            printed = sum(duration(row, "elapsed")[unit] for row in rows)
            assert total >= printed, f"R10 {kind} total is less than its printed spans"
            if not omitted:
                assert total - printed < max(1, len(rows)), f"R10 {kind} total differs from its spans"
    for kind in COUNTED_KINDS:
        kind_count = int(window[f"{kind}_n"])
        assert kind_count >= len(by_kind[kind]), f"R10 {kind} count is less than its printed spans"
        if not omitted:
            assert kind_count == len(by_kind[kind]), f"R10 {kind} count differs from its spans"

    if case not in ("trace-held", "trace-overflow"):
        return
    task_addresses = [assignments(line) for line in lines if line.startswith("[R10_TEST] held_pc=")]
    assert len(task_addresses) == 1, "missing fixture task callback addresses"
    addresses = {key: int(value, 16) for key, value in task_addresses[0].items()}
    task_pcs = [int(row["pc"], 16) for row in by_kind["task"]]
    assert addresses["held_pc"] in task_pcs, "R10 did not record the scheduled fixture task"
    assert addresses["never_due_pc"] not in task_pcs, "R10 recorded a task whose callback was not due"
    assert duration(window, "press")[1] >= 2000, "R10 press time excluded the pressed callback"
    assert duration(window, "input")[1] >= 1000, "R10 input time excluded work after the pressed callback"
    read_wall, read_cpu = duration(window, "read")
    assert read_wall - read_cpu >= 2000, "R10 read time excluded the delay in the driver"

    if case == "trace-held":
        assert callback - end >= 10000, "R10 window included the wait to complete the release report"
        assert task_pcs == [addresses["held_pc"]] and int(window["task_n"]) == 1, (
            "R10 task spans do not match actual callbacks"
        )
        assert duration(window, "task")[1] >= 2000, "R10 task time excluded work in the callback"
        gap_wall, gap_cpu = duration(window, "gap")
        assert gap_wall - gap_cpu >= 8000, "R10 gap time excluded the pause outside callbacks"
        for kind in ("move", "steady", "empty", "partial"):
            assert len(by_kind[kind]) == int(window[f"{kind}_n"]) == 1, f"expected one R10 {kind} sample"
            assert duration(window, kind)[1] >= 1000, f"R10 {kind} time excluded LVGL processing"
        move = by_kind["move"][0]
        assert (int(move["x"]), int(move["y"])) == (858, 521), "R10 move point differs from the delivered frame"
    else:
        assert omitted > 0 and indexes[-1] > SPAN_PREFIX, "R10 overflow did not keep a late span"
        tail = spans[-1]
        assert tail["kind"] == "task" and int(tail["pc"], 16) == addresses["deleting_pc"], (
            "R10 overflow did not retain the late self-deleting task callback"
        )
        assert int(tail["end_us"]) < end, "R10 overflow must keep recording after the late long task"
        task_wall, task_cpu = duration(tail, "elapsed")
        assert task_cpu >= 12000 and task_wall - task_cpu >= 60000, "R10 late task time excluded its callback"
        assert int(window["task_n"]) == 17 and int(window["empty_n"]) == 16, "R10 counts omitted callbacks"
        assert duration(window, "task")[1] >= 56000, "R10 task total lost work from omitted callbacks"
        for kind, expected in (("move", 1), ("partial", 2)):
            assert not by_kind[kind] and int(window[f"{kind}_n"]) == expected and duration(window, kind)[1] >= expected * 1000, (
                f"R10 {kind} total lost processing outside the retained prefix"
            )


def check_refresh_trace(case, output, enabled):
    lines = output.splitlines()
    expected = {"trace-refresh": 3, "trace-refresh-none": 0, "trace-refresh-empty": 1,
                "trace-refresh-capacity": 1, "trace-draw-cold": 1, "trace-draw-warm": 1,
                "trace-draw-background": 1, "trace-draw-mixed": 4, "trace-draw-capacity": 1, **dict.fromkeys(MAIN_CASES, 1)}
    positions = [i for i, line in enumerate(lines) if line.startswith("[PERF_R11]")]
    if not enabled or case not in expected:
        assert not positions, "unexpected R11 output for an unregistered, cancelled or disabled contact"
        return

    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    summaries = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R11] refresh ")]
    assert len(summaries) == 1, f"expected one deferred R11 refresh summary, got {len(summaries)}"
    assert all(begin < i < end for i in positions), "R11 printed outside the deferred report"
    summary = summaries[0]
    window = next(assignments(line) for line in lines if line.startswith("[PERF_R10] window "))
    fixture = next(assignments(line) for line in lines if line.startswith("[R11_TEST] refresh_pc="))
    assert summary["callback_us"] == window["callback_us"], "R11 paired to a different release callback"
    tasks = [assignments(line) for line in lines if line.startswith("[PERF_R10] span ") and " kind=task " in line]
    refreshes = [task for task in tasks if task["pc"] == fixture["refresh_pc"]]
    assert int(summary["refresh_n"]) == expected[case], "wrong in-window refresh count"
    if case == "trace-refresh-none":
        assert len(tasks) == 2 and len(refreshes) == 1, "missing the direct refresh or the second display's refresh"
        assert len(positions) == 1, "zero-refresh exit printed stale refresh details"
        return
    assert len(refreshes) == expected[case], "missing the corresponding R10 task spans"

    longest = max(refreshes, key=lambda row: duration(row, "elapsed")[0])
    for key in ("index", "start_us", "end_us"):
        assert summary[key] == longest[key], f"R11 {key} differs from the longest R10 refresh"
    total = duration(summary, "total")
    assert total == duration(longest, "elapsed"), "R11 total differs from the R10 task duration"
    categories = ("join", "draw", "gui_wait", "copy", "flush_ready", "tail", "other")
    for unit in range(2):
        parts = [duration(summary, key)[unit] for key in categories]
        assert min(parts) >= 0 and 0 <= total[unit] - sum(parts) < len(parts), "R11 phase accounting mismatch"
    assert all(duration(summary, key) == (0, 0) for key in ("gui_wait", "copy", "flush_ready")), (
        "invented platform display flush work"
    )
    gui_rows = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R11] gui ")]
    assert len(gui_rows) == 1, "missing or duplicated GUI detail"
    gui = gui_rows[0]
    assert gui["callback_us"] == summary["callback_us"] and gui["index"] == summary["index"]
    assert all(int(gui[key]) == -1 for key in ("wait_start_us", "acquired_us", "worker_start_us", "worker_end_us"))
    assert all(int(gui[key]) == 0 for key in (
        "copied_strips", "copied_pixels", "cleared_bytes", "holds", "overlap_us", "truncated",
    ))
    assert duration(gui, "worker_hold") == (-1, -1), "worker timestamps leaked into the host display"

    if case == "trace-draw-mixed":
        expected_areas, invalid = [(100, 40, 129, 69, 1)], 1
    elif case == "trace-draw-background":
        expected_areas, invalid = [(9, 10, 95, 96, 1)], 1
    elif case in DRAW_CASES or case in MAIN_CASES:
        expected_areas, invalid = [(818, 483, 904, 569, 1)], 1
    elif case == "trace-refresh-capacity":
        limit = int(fixture["area_limit"])
        points = [(2 * (i % 64), 2 * (i // 64)) for i in range(limit)]
        expected_areas = [(x, y, x, y, 1) for x, y in points]
        invalid = limit
    elif case == "trace-refresh-empty":
        expected_areas, invalid = [], 0
    elif longest == refreshes[1]:
        expected_areas, invalid = [(0, 19, 63, 46, 2), (110, 8, 125, 13, 1)], 3
        draw_wall, draw_cpu = duration(summary, "draw")
        tail_wall, tail_cpu = duration(summary, "tail")
        assert draw_wall >= 2500 and draw_cpu >= 2500, "R11 draw lost screen design callbacks"
        assert tail_wall - tail_cpu >= 50000, "R11 tail lost the wait in LVGL's monitor callback"
    else:
        # A descheduled host can make one of the single-area refreshes longest.
        expected_areas, invalid = [(2, 3, 6, 7, 1)], 1
    details = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R11] area ")]
    assert len({row["area"] for row in details}) == len(details), "duplicate R11 area identifier"
    assert all(row["index"] == summary["index"] and row["callback_us"] == summary["callback_us"]
               for row in details), "R11 area belongs to a different refresh"
    coords_and_strips = [tuple(int(row[key]) for key in ("x1", "y1", "x2", "y2", "strips")) for row in details]
    assert sorted(coords_and_strips) == sorted(expected_areas), "R11 merged rectangles or per-area strips differ"
    pixels = sum((x2 - x1 + 1) * (y2 - y1 + 1) for x1, y1, x2, y2, _ in expected_areas)
    strips = sum(area[-1] for area in expected_areas)
    assert [int(summary[key]) for key in ("invalid", "areas", "pixels", "strips")] == [
        invalid, len(expected_areas), pixels, strips,
    ], "R11 invalidation, pixel or strip counts differ from real rendering"


def check_button_draw_trace(case, output, enabled):
    lines = output.splitlines()
    if case in ("trace-draw-cold", "trace-draw-warm"):
        pixels = next(assignments(line) for line in lines if line.startswith("[R12_TEST] pixels_normal="))
        # FNV-1a of the actual flush buffer from R11, with the shipped MEIOU ROM.
        assert (pixels["pixels_normal"], pixels["pixels_pressed"]) == ("fedf8913", "d59e99d7"), (
            "exit rectangle pixels differ from the original renderer"
        )
    positions = [i for i, line in enumerate(lines) if line.startswith("[PERF_R12]")]
    eligible = {"trace-refresh": 1, "trace-refresh-none": 0, "trace-refresh-empty": 0,
                "trace-refresh-capacity": 0, **dict.fromkeys((*DRAW_CASES, *MAIN_CASES), 1), "trace-draw-mixed": 3}
    if not enabled or case not in eligible:
        assert not positions, "unexpected R12 drawing after cancellation, for another object or with diagnostics off"
        return
    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    assert all(begin < i < end for i in positions), "R12 printed before the deferred release report"
    rects = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R12] rect ")]
    assert len(rects) == 1, f"expected one R12 button rectangle, got {len(rects)}"
    rect = rects[0]
    r11 = next(assignments(line) for line in lines if line.startswith("[PERF_R11] refresh "))
    assert rect["callback_us"] == r11["callback_us"], "R12 paired to a different contact"
    assert int(rect["refresh_n"]) == eligible[case], "unexpected count of refreshes intersecting the exit"
    if not eligible[case]:
        assert rect["index"] == "-1" and rect["r11_index"] == r11.get("index", "-1")
        assert len(positions) == 1, "empty R12 window retained stale draw details"
        return
    refresh_pc = next(assignments(line)["refresh_pc"] for line in lines if line.startswith("[R11_TEST] refresh_pc"))
    tasks = [assignments(line) for line in lines if line.startswith("[PERF_R10] span ") and "kind=task " in line]
    refresh_steps = [task["index"] for task in tasks if task["pc"] == refresh_pc]
    assert rect["index"] in refresh_steps and rect["r11_index"] == r11["index"], "R12 refresh index mismatch"
    selected_task = next(task for task in tasks if task["index"] == rect["index"])
    assert all(rect[field] == selected_task[field] for field in ("start_us", "end_us"))
    assert all(assignments(lines[i])["callback_us"] == rect["callback_us"] and
               assignments(lines[i])["index"] == rect["index"] for i in positions), "R12 rows span different refreshes"
    if case not in DRAW_CASES:
        return

    background = case == "trace-draw-background"
    bounds = (9, 10, 95, 96) if background else (818, 483, 904, 569)
    assert tuple(int(rect[key]) for key in ("x1", "y1", "x2", "y2")) == bounds
    mixed = case == "trace-draw-mixed"
    assert rect["index"] == refresh_steps[1 if mixed else 0]
    assert (rect["index"] != r11["index"]) == mixed, "R12 failed to retain the button work independently of R11"
    assert (int(rect["strips"]), int(rect["mixed_strips"])) == ((3, 6) if mixed else (1, 0))
    assert all(value > 0 for value in duration(rect, "draw")), "missing full-strip wall or CPU time"
    for unit in range(2):
        remainder = duration(rect, "draw")[unit] - duration(rect, "full_obj")[unit] - duration(rect, "other")[unit]
        assert 0 <= remainder <= 1, "whole-strip object callbacks and remainder do not add up"
    if mixed:
        assert min(duration(rect, "mixed_obj")) > 0, "straddling strips lost fully clipped object work"
        assert int(rect["mixed_skips"]) > 0, "straddling callbacks must be identified"
    else:
        assert duration(rect, "mixed_obj") == (0, 0), "mixed work attributed to a wholly contained strip"
    fixture = next(assignments(line) for line in lines if line.startswith("[R12_TEST] button="))
    objects = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R12] object ")]
    by_obj = {row["obj"]: row for row in objects}
    assert len(by_obj) == len(objects) and fixture["outside"] not in by_obj, "wrong R12 object identities"
    images = [assignments(lines[i]) for i in positions if lines[i].startswith("[PERF_R12] image ")]
    owners = {(row["owner"], row["asset"]): row for row in images}
    assert len(owners) == len(images), "duplicate image rows"
    assert all(int(row["res_type"]) == (-1 if row["asset"] == "overflow" else 0) for row in images)
    if case == "trace-draw-capacity":
        assert int(rect["objects"]) == 8 and len(objects) == 9
        # Six ordinary images, the exit's pressed image, and one overflow row.
        # The reserved ordinary-state slot belongs only to the exit button.
        assert int(rect["images"]) == 7 and len(images) == 8
        overflow = next(row for row in objects if row["role"] == "overflow")
        assert sum(int(overflow[field]) for field in ("cover_n", "main_n", "post_n")) == int(rect["object_omitted"]) > 0
        assert int(owners["0x0", "overflow"]["calls"]) == int(rect["image_omitted"]) > 0
        assert sum(int(row["calls"]) for row in images) == 42, "bounded image table lost draws"
        assert fixture["button"] in by_obj and by_obj[fixture["button"]]["role"] == "exit", (
            "late exit object lost after table overflow"
        )
        assert (fixture["button"], "exit_pressed") in owners, "late exit PNG lost after table overflow"
        pressed = owners[fixture["button"], "exit_pressed"]
        assert int(pressed["misses"]) == int(pressed["decode_n"]) == int(pressed["convert_n"]) == 1
        return
    for name, role in (("screen", "screen"), ("top", "top"), ("system", "system"),
                       ("button", "exit"), ("parent", "object"), ("overlap", "object")):
        assert fixture[name] in by_obj and by_obj[fixture[name]]["role"] == role, f"missing {name} design callback"
    for name in ("screen", "top", "system", "parent"):
        assert int(by_obj[fixture[name]]["main_n"]) == int(rect["strips"]), f"counted {name} outside the button"
    assert int(by_obj[fixture["button"]]["main_n"]) == int(rect["strips"]) + int(rect["mixed_strips"])
    assert [int(by_obj[fixture[name]]["id"]) for name in ("button", "parent", "overlap")] == [8, 41, 42]
    overlap = by_obj[fixture["overlap"]]
    overlap_count = (int(next(assignments(line)["overlap_main"] for line in lines if
                              line.startswith("[R12_TEST] overlap_main="))) if mixed else 1)
    assert int(overlap["main_n"]) == overlap_count, "lost or duplicated the overlapping object's main callback"
    wall, cpu = duration(overlap, "main")
    assert cpu >= overlap_count * 1100 and wall - cpu >= overlap_count * 1300, "overlapping object's timing omitted work"
    if mixed:
        assert all(part >= work for part, work in zip(duration(rect, "mixed_obj"), (wall, cpu)))

    other_asset = "exit_normal" if mixed else "rom"
    expected = {(fixture["button"], "exit_pressed"), (fixture["overlap"], other_asset)}
    sources = next(assignments(line) for line in lines if line.startswith("[R12_TEST] pressed_src="))
    if background:
        expected.add(("0x0", "rom"))
        assert ("0x0", "rom") in owners, "display background missing from image work"
        backdrop = owners["0x0", "rom"]
        assert backdrop["src"] == sources["backdrop_src"] and int(backdrop["map_n"]) == 1
        assert int(backdrop["misses"]) == int(backdrop["decode_n"]) == int(backdrop["convert_n"]) == 1
    assert set(owners) == expected, "image work attributed to the wrong ROM asset or object"
    other = owners[fixture["overlap"], other_asset]
    assert other["src"] == sources["normal_src" if mixed else "icon_src"]
    assert int(other["calls"]) == overlap_count and int(other["map_n"]) == overlap_count
    pressed = owners[fixture["button"], "exit_pressed"]
    assert pressed["src"] == sources["pressed_src"] and (int(pressed["width"]), int(pressed["height"])) == (87, 87)
    expected_calls = 9 if mixed else 1
    misses = 0 if case == "trace-draw-warm" else 1
    assert tuple(int(pressed[field]) for field in ("calls", "hits", "misses", "bypasses", "failures")) == (
        expected_calls, expected_calls - misses, misses, 0, 0
    ), "cache accounting differs from the real cold or primed pressed PNG"
    assert int(pressed["decode_n"]) == int(pressed["convert_n"]) == misses
    assert int(pressed["map_n"]) == expected_calls and int(pressed["blend_n"]) >= expected_calls
    for field in ("total", "cache", "decode", "convert", "map", "blend"):
        assert min(duration(pressed, field)) >= 0, f"missing {field} clock"
    for unit in range(2):
        assert duration(pressed, "total")[unit] >= duration(pressed, "cache")[unit] + duration(pressed, "map")[unit]
        assert duration(pressed, "cache")[unit] >= duration(pressed, "decode")[unit] + duration(pressed, "convert")[unit]
        assert duration(pressed, "map")[unit] >= duration(pressed, "blend")[unit]
    if not misses:
        assert duration(pressed, "decode") == duration(pressed, "convert") == (0, 0)
    else:
        assert min(duration(pressed, "decode")) > 0 and min(duration(pressed, "convert")) > 0
    assert min(duration(pressed, "map")) > 0 and min(duration(pressed, "blend")) > 0


def check_main_trace(case, output, enabled):
    lines = output.splitlines()
    # Flush-buffer hashes from the same fixtures on the R12 renderer.
    golden = {"trace-main-themed": "d59e99d7", "trace-main-header-failure": "64b4beff",
              "trace-main-repeat": "a7f49390"}
    if case in golden:
        pixels = next(assignments(line)["pixels"] for line in lines if line.startswith("[R13_TEST] pixels="))
        assert pixels == golden[case], "R13 changed the rendered button"
    positions = [i for i, line in enumerate(lines) if line.startswith("[PERF_R13]")]
    exits = [assignments(line) for line in lines if line.startswith("[PERF_R12] object ") and "role=exit " in line]
    exits = [row for row in exits if int(row["main_n"])]
    if enabled and case in (*MAIN_CASES, *DRAW_CASES):
        assert len(exits) == 1, "missing target main callback"
    if not enabled or not exits:
        assert not positions, "main phases reported without a corresponding R12 exit"
        return
    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    assert all(begin < i < end for i in positions), "R13 printed during rendering or after the one-shot report"
    assert [lines[i].split()[1] for i in positions] == ["main", "style", "rect", "pattern"]
    main, style, rect, pattern = (assignments(lines[i]) for i in positions)
    target, = exits
    for row in (main, style, rect, pattern):
        assert (row["callback_us"], row["index"], row["owner"]) == (target["callback_us"], target["index"], target["obj"])
    assert main["main_n"] == target["main_n"] and duration(main, "total") == duration(target, "main")
    assert main["base_n"] == main["main_n"], "the target did not delegate to the measured object drawing path"
    for row, parent, children in (
        (main, "total", ("dispatch", "defaults", "border_post", "style", "coords", "rect", "corner")),
        (main, "total", ("core", "outside_core")),
        (style, "total", ("base", "bg", "border", "outline", "pattern", "shadow", "value", "scale")),
        (rect, "total", ("other", "shadow", "bg", "pattern", "border", "value", "outline")),
        (pattern, "total", ("prepare", "header", "paint", "cleanup")),
        (pattern, "paint", ("core", "paint_other")),
    ):
        for unit, total in enumerate(duration(row, parent)):
            parts = [duration(row, key)[unit] for key in children]
            assert min(parts) >= 0 and 0 <= total - sum(parts) < len(parts), f"unreconciled {parent}: {children}"
    for parent, key, child in ((main, "style", style), (main, "rect", rect), (rect, "pattern", pattern)):
        assert duration(parent, key) == duration(child, "total")
    images = [assignments(line) for line in lines if line.startswith("[PERF_R12] image ")]
    images = [row for row in images if row["owner"] == main["owner"]]
    assert int(main["core_n"]) == sum(int(row["calls"]) for row in images)
    for unit, total in enumerate(duration(main, "core")):
        assert 0 <= total - sum(duration(row, "self")[unit] for row in images) < max(1, len(images))
    assert duration(main, "core") == duration(pattern, "core")
    if case == "trace-main-header-failure":
        assert (pattern["header_n"], pattern["paint_n"], main["core_n"]) == ("1", "0", "0")
        wall, cpu = duration(pattern, "header")
        assert cpu >= 1900 and wall - cpu >= 3800, "the slow, failed lookup escaped header timing"
    if case == "trace-main-repeat":
        assert (pattern["header_n"], pattern["paint_n"], main["core_n"]) == ("1", "1", "4")
    if case == "trace-main-themed":
        assert int(target["state"], 0) == 0x12 and (pattern["header_n"], main["core_n"]) == ("1", "1")


HEADER_PHASES = ("entry", "dispatch", "callback", "descriptor", "signature", "ihdr", "validate", "return")
USAGE_COUNTERS = ("utime_us", "stime_us", "minflt", "majflt", "nvcsw", "nivcsw")


def check_header_trace(output, present, failed=False):
    lines = output.splitlines()
    rows = [line for line in lines if line.startswith("[PERF_R15]")]
    if not present:
        assert not rows, "header probes escaped the registered exit icon/selected contact"
        return
    begin, end = lines.index("[R11_TEST] report begin"), lines.index("[R11_TEST] report end")
    assert not any(line.startswith("[PERF_R15]") for line in lines[:begin] + lines[end:])
    assert rows[0].startswith("[PERF_R15] header ") and all(l.startswith("[PERF_R15] phase ") for l in rows[1:])
    summary = assignments(rows[0])
    phases = {row["phase"]: row for row in map(assignments, rows[1:])}
    assert len(phases) == len(rows) - 1 and set(phases) <= set(HEADER_PHASES)
    main, = (assignments(l) for l in lines if l.startswith("[PERF_R13] main "))
    pattern, = (assignments(l) for l in lines if l.startswith("[PERF_R13] pattern "))
    key = ("callback_us", "index", "owner")
    assert all(main[k] == pattern[k] == summary[k] for k in key)
    assert all(all(row[k] == summary[k] for k in (*key, "src")) for row in phases.values())
    assert summary["asset"] == "exit_pressed" and int(summary["src"], 16) != 0
    assert summary["calls"] == summary["r13_header_n"] == pattern["header_n"]
    assert duration(summary, "total") == duration(pattern, "header")
    assert int(summary["samples"]) == int(summary["calls"]) + sum(int(r["segments"]) for r in phases.values())
    for axis, total in enumerate(duration(summary, "total")):
        parts = [duration(summary, "probe")[axis], *(duration(r, "elapsed")[axis] for r in phases.values())]
        assert min(parts) >= 0 and 0 <= total - sum(parts) < len(parts), "R15 phases do not reconcile to R13"
    assert summary["png"] == summary["calls"] and int(summary["longest_pc"], 16) != 0
    if failed:
        assert int(summary["ok"]) == int(summary["last_ok_pc"], 16) == 0
        assert int(summary["callbacks"]) == int(summary["rejects"]) > int(summary["png"])
        assert "signature" not in phases and "ihdr" not in phases and "validate" not in phases
        wall, cpu = duration(phases["callback"], "elapsed")
        assert cpu >= 1900 and wall - cpu >= 3800, "failed decoder escaped callback accounting"
    else:
        assert set(phases) == set(HEADER_PHASES)
        image, = (assignments(l) for l in lines if l.startswith("[PERF_R12] image ")
                  and "asset=exit_pressed " in l and assignments(l)["owner"] == summary["owner"])
        assert image["src"] == summary["src"]
        assert summary["ok"] == summary["calls"] == summary["callbacks"] and summary["rejects"] == "0"
        assert summary["last_ok_pc"] == summary["longest_pc"]
    if int(summary["unavailable"]) == 0 and int(summary["regressions"]) == 0:
        for field in USAGE_COUNTERS:
            values = [int(r[field]) for r in phases.values()]
            assert min(values) >= 0 and sum(values) == int(summary[field]), f"lost thread counter {field}"


def build_touch_replay(fixture, source, temp, trace, sanitize, extra_flags=()):
    binary = Path(temp) / "test_touch_frames"
    lvgl_sources = sorted((source / "lvgl/src").glob("*/*.c"))
    (Path(temp) / "rom.bin").symlink_to(source / "layout/resource/rom.bin")
    command = [
        os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
        "-ffunction-sections", "-fdata-sections",
        "-DLV_LVGL_H_INCLUDE_SIMPLE", "-I" + str(source / "lvgl"), "-I" + str(source),
        '-DROM_BIN_PATH="rom.bin"', '-DROM_BIN_TEMP_PATH="fallback-rom.bin"',
        str(fixture), str(source / "lv_drivers/lv_port_indev.c"),
        str(source / "lv_drivers/monitor_refresh_trace.c"),
        str(source / "lv_drivers/monitor_button_draw_trace.c"),
        str(source / "api/png_lib/lv_png.c"), str(source / "api/png_lib/lodepng.c"),
        *(str(path) for path in lvgl_sources),
        "-Wl,--gc-sections", "-Wl,--wrap=open", "-Wl,--wrap=read", "-Wl,--wrap=__read_chk",
        "-Wl,--wrap=ioctl",
        "-pthread", "-lm", "-o", str(binary),
    ]
    if trace:
        command += ["-DPERF_TRACE_VERBOSE=1", "-Wl,--wrap=printf", "-Wl,--wrap=__printf_chk"]
    if sanitize:
        command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"]
    subprocess.run([*command, *extra_flags], cwd=temp, check=True)
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--trace", action="store_true", help="check legacy and R9–R15 touch diagnostics")
    parser.add_argument("cases", nargs="*", metavar="case")
    args = parser.parse_args()
    cases = args.cases or CASES
    if any(case not in CASES for case in cases):
        parser.error("valid cases are " + ", ".join(CASES))
    fixture = Path(__file__).resolve().with_suffix(".c")
    source = fixture.parent.parent / "src"
    with tempfile.TemporaryDirectory(prefix="meiou-touch-frames-") as temp:
        binary = build_touch_replay(fixture, source, temp, args.trace, args.sanitize)
        failures = []
        for case in cases:
            result = subprocess.run([str(binary), case], cwd=temp, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=10)
            print(result.stdout, end="")
            if result.returncode:
                failures.append(case)
            elif not check_trace(case, result.stdout, args.trace):
                print(f"{case}: unexpected legacy touch diagnostics")
                failures.append(case)
            elif not check_exit_trace(case, result.stdout, args.trace):
                print(f"{case}: unexpected R9 exit diagnostics")
                failures.append(case)
            else:
                try:
                    check_held_trace(case, result.stdout, args.trace)
                    check_refresh_trace(case, result.stdout, args.trace)
                    check_button_draw_trace(case, result.stdout, args.trace)
                    check_main_trace(case, result.stdout, args.trace)
                    check_header_trace(result.stdout, args.trace and case in (*DRAW_CASES, "trace-main-themed",
                                       "trace-main-header-failure"), case == "trace-main-header-failure")
                except (AssertionError, KeyError, StopIteration) as error:
                    print(f"{case}: {error}")
                    failures.append(case)
    if failures:
        raise SystemExit("FAIL touch frames cases " + ", ".join(failures))
    print(f"PASS touch frames suite ({len(cases)} cases)")


if __name__ == "__main__":
    main()
