#!/usr/bin/env python3
"""Host behavior tests for retained image pixels and PNG resource validation.

Uses the production cache, PNG callbacks, decoder registry, and lodepng with
tracked host allocations. Codec scratch memory is measured separately from
the retained-pixel budget; these tests do not measure target UI frame times.
"""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    # Allows the same behavioral tests to run on the pre-change descriptor.
    has_bytes = "uint32_t cache_bytes;" in (
        root / "src/lvgl/src/lv_draw/lv_img_decoder.h"
    ).read_text()
    variants = [
        ("cache", "test_image_cache.c", {},
         ["hit", "budget", "slots", "multiple-evictions", "external-close", "resize", "failure", "actual-size", "life-limit"]),
        ("cache-disabled", "test_image_cache.c", {"TEST_CACHE_SLOTS": "0"}, ["no-cache"]),
        ("png", "test_png_cache.c", {},
         ["budget", "owned-capacity", "raw", "bounds", "headers", "decode-failure", "real-png"]),
        ("png16", "test_png_cache.c", {"TEST_COLOR_DEPTH": "16"},
         ["owned-capacity", "budget", "real-png"]),
        ("png-small", "test_png_cache.c", {"LV_IMG_CACHE_MAX_BYTES": "1024U"}, ["small-budget"]),
        ("png-zero", "test_png_cache.c", {"LV_IMG_CACHE_MAX_BYTES": "0U"}, ["small-budget"]),
        ("png-disabled", "test_png_cache.c", {"TEST_CACHE_SLOTS": "0"}, ["no-cache"]),
    ]
    failures = []
    passed = 0
    with tempfile.TemporaryDirectory(prefix="meiou-image-cache-") as temporary:
        host_config = Path(temporary) / "host_config.h"
        host_config.write_text(
            f'#include "{root / "src/lv_conf.h"}"\n'
            "#undef LV_USE_DEBUG\n#define LV_USE_DEBUG 0\n"
            "#undef LV_USE_LOG\n#define LV_USE_LOG 0\n"
            "#undef LV_MEMCPY_MEMSET_STD\n#define LV_MEMCPY_MEMSET_STD 1\n"
            "#define LV_ARCH_64\n"
            "#ifndef LV_IMG_CACHE_MAX_BYTES\n#define LV_IMG_CACHE_MAX_BYTES (4U * 1024U * 1024U)\n#endif\n"
            "#ifdef TEST_CACHE_SLOTS\n#undef LV_IMG_CACHE_DEF_SIZE\n#define LV_IMG_CACHE_DEF_SIZE TEST_CACHE_SLOTS\n#endif\n"
            "#ifdef TEST_COLOR_DEPTH\n#undef LV_COLOR_DEPTH\n#define LV_COLOR_DEPTH TEST_COLOR_DEPTH\n"
            "#undef LV_COLOR_SCREEN_TRANSP\n#define LV_COLOR_SCREEN_TRANSP 0\n#endif\n"
        )
        for name, filename, defines, cases in variants:
            executable = Path(temporary) / name
            command = [os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
                       "-ffunction-sections", "-fdata-sections", "-Wall", "-Wextra",
                       "-Wno-unused-parameter", "-DLV_LVGL_H_INCLUDE_SIMPLE",
                       f"-DTEST_HAS_CACHE_BYTES={int(has_bytes)}",
                       "-include", str(host_config), "-I" + str(root / "src/lvgl"),
                       "-I" + str(root / "src")]
            command.extend(f"-D{key}={value}" for key, value in defines.items())
            command.append(str(root / "tests" / filename))
            if filename == "test_png_cache.c":
                command.extend(str(root / path) for path in (
                    "src/lvgl/src/lv_draw/lv_img_decoder.c", "src/lvgl/src/lv_misc/lv_ll.c"))
            command.extend(["-Wl,--gc-sections", "-o", str(executable)])
            if options.sanitize:
                command.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                                "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"])
            subprocess.run(command, check=True)
            for case in cases:
                result = subprocess.run([str(executable), case], cwd=temporary, timeout=20)
                if result.returncode:
                    failures.append(f"{name}/{case} ({result.returncode})")
                else:
                    passed += 1
    if failures:
        raise SystemExit(f"FAIL {len(failures)} image-cache scenarios; {passed} passed: " + ", ".join(failures))
    print(f"PASS all {passed} image-cache scenarios across {len(variants)} host configurations")


if __name__ == "__main__":
    main()
