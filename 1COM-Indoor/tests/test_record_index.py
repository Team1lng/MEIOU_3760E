#!/usr/bin/env python3
"""Exercise the real recording index on temporary files, with syscall faults."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


CASES = (
    "empty", "raw", "boundaries", "linear-scan", "capacity", "corrupt", "unsafe",
    "snapshots", "append", "mark-read", "remove", "bulk", "short-io",
    "write-errors", "readonly", "durability", "full-delete", "pinned-dir",
    "concurrent", "append-readers", "cleanup", "external-change", "callback-errors", "bulk-max",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if set(args.cases) - set(CASES):
        parser.error("unknown scenario")
    root = Path(__file__).resolve().parent.parent
    failures = []
    with tempfile.TemporaryDirectory(prefix="meiou-record-index-") as temp:
        executable = Path(temp) / "record-index"
        common = [os.environ.get("HOST_CC", "gcc"), "-std=gnu11", "-O1", "-g",
                  "-Wall", "-Wextra", "-Werror", "-pthread",
                  "-I" + str(root / "src/include/api")]
        command = common + [str(root / "tests/test_record_index.c"), "-o", str(executable)]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"]
        subprocess.run(command, check=True)
        for case in args.cases or CASES:
            run = subprocess.run([str(executable), case], cwd=temp, timeout=60)
            if run.returncode:
                failures.append(f"{case} ({run.returncode})")
        # Measure production storage separately from host fixture/fault state.
        obj = Path(temp) / "record_index.o"
        subprocess.run(common + ["-fstack-usage", "-c",
                                 str(root / "src/api/filelist/record_index.c"),
                                 "-o", str(obj)], check=True)
        sizes = subprocess.check_output(["size", str(obj)], text=True).splitlines()[1].split()
        owned_static = int(sizes[1]) + int(sizes[2])
        frames = [int(line.split("\t")[1]) for line in obj.with_suffix(".su").read_text().splitlines()]
        assert owned_static < 128 * 1024, owned_static
        assert max(frames, default=0) < 16 * 1024, frames
        undefined = subprocess.check_output(["nm", "-u", str(obj)], text=True).splitlines()
        symbols = {line.split()[-1] for line in undefined}
        assert not symbols.intersection({"malloc", "calloc", "realloc", "mmap", "pthread_create"}), symbols
        print(f"Production index: {owned_static} static bytes; largest host stack frame {max(frames, default=0)} bytes", flush=True)
    if failures:
        raise SystemExit("FAIL record-index scenarios: " + ", ".join(failures))
    print(f"PASS all {len(args.cases or CASES)} record-index scenarios", flush=True)


if __name__ == "__main__":
    main()
