#!/usr/bin/env python3
"""Compile and run the real RTSP receive buffer and DummySink dispatch on a host.

Usage:
    python3 tests/test_rtsp_client.py
    python3 tests/test_rtsp_client.py --source-root /path/to/baseline/1COM-Indoor
    ASAN_OPTIONS=detect_leaks=0 python3 tests/test_rtsp_client.py --sanitize

The optional source root selects testRTSPClient.cpp for the callback regression
test; the receive buffer tests always use the helper beside this test suite.
Hardware endpoints and live555 are stubbed in test_rtsp_receive_buffer.cpp.
"""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def extract_sink(source):
    """Keep the production class and functions unchanged, excluding SDK includes."""
    sink_class = source[
        source.index("class DummySink :"):
        source.index("#define RTSP_CLIENT_VERBOSITY_LEVEL")
    ]
    construction = source[
        source.index('// Implementation of "DummySink":'):
        source.index("// If you don't want to see debugging")
    ]
    dispatch = source[source.index("static void live555_rtsp_stream_insert"):]
    return sink_class + construction + dispatch


def main():
    test_directory = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path, default=test_directory.parent)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    options = parser.parse_args()

    source_file = options.source_root / "src/api/network/testRTSPClient.cpp"
    source = source_file.read_text()
    with tempfile.TemporaryDirectory(prefix="rtsp-client-test-") as temporary:
        directory = Path(temporary)
        implementation = directory / "dummy_sink_actual.inc"
        implementation.write_text(extract_sink(source))
        executable = directory / "test_rtsp_client"
        command = [
            options.cxx, "-std=c++14", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-pedantic",
            '-DRTSP_DUMMY_SINK_IMPLEMENTATION="{}"'.format(implementation),
            str(test_directory / "test_rtsp_receive_buffer.cpp"),
            "-o", str(executable),
        ]
        if options.sanitize:
            command.extend(["-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
        subprocess.run(command, check=True)
        # Keep any crash dumps from a baseline regression run out of the project.
        subprocess.run([str(executable)], check=True, cwd=temporary)


if __name__ == "__main__":
    main()
