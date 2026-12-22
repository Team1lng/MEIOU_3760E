#!/usr/bin/env python3
"""Build the bounded MEIOU field-upgrade format without an archive or scripts."""
# SPDX-License-Identifier: GPL-2.0-or-later
import argparse
import fcntl
import hashlib
import os
from pathlib import Path
import re
import stat
import struct
import sys
import tempfile


HEADER_SIZE = 4096
CHUNK_SIZE = 65536
PARTITIONS = {
    "DTB": ("EVB_CBDM_AK3760E_V1.0.1.dtb", 77824),
    "KERNEL": ("uImage", 1740800),
    "LOGO": ("anyka_logo.rgb", 204800),
    "USR": ("usr.sqsh4", 3276800),
    "APP": ("app.sqsh4", 5120000),
    "ROOTFS": ("root.sqsh4", 2560000),
}


def image_header_valid(partition, header, length):
    """Sanity check the known image containers, not their filesystem contents."""
    if partition in {"APP", "USR", "ROOTFS"}:
        return (length >= 96 and header[:4] == b"hsqs"
                and struct.unpack_from("<HH", header, 28) == (4, 0)
                and 96 <= struct.unpack_from("<Q", header, 40)[0] <= length)
    if partition == "KERNEL":
        return (length >= 64 and header[:4] == b"\x27\x05\x19\x56"
                and struct.unpack_from(">I", header, 12)[0] == length - 64)
    if partition == "DTB":
        return (length >= 40 and header[:4] == b"\xd0\x0d\xfe\xed"
                and 40 <= struct.unpack_from(">I", header, 4)[0] <= length)
    return True


def snapshot(info):
    return (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns)


def output_is_safe(output, sources):
    try:
        info = output.lstat()
    except FileNotFoundError:
        return
    if not stat.S_ISREG(info.st_mode):
        raise ValueError("output must be a regular file, not a symlink or device")
    if any((info.st_dev, info.st_ino) == (source.st_dev, source.st_ino)
           for _, _, source in sources):
        raise ValueError("output aliases an input image")


def build_package(kind, version, input_dir, output):
    if kind not in {"app", "system"}:
        raise ValueError("kind must be app or system")
    if re.fullmatch(r"[A-Za-z0-9._-]{1,64}", version) is None:
        raise ValueError("version must contain 1..64 ASCII letters, digits, dots, '_' or '-'")
    names = ["APP"] if kind == "app" else list(PARTITIONS)
    output = Path(output)
    sources = []
    temporary = None
    directory_fd = os.open(input_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        # Keep descriptors open: a path replacement must not change the input.
        for partition in names:
            filename, capacity = PARTITIONS[partition]
            descriptor = os.open(filename, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK,
                                 dir_fd=directory_fd)
            try:
                info = os.fstat(descriptor)
                if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= capacity:
                    raise ValueError(f"{filename}: expected a nonempty regular file no larger than {capacity} bytes")
                fcntl.flock(descriptor, fcntl.LOCK_SH | fcntl.LOCK_NB)
                header = os.pread(descriptor, min(96, info.st_size), 0)
                if len(header) != min(96, info.st_size) or not image_header_valid(partition, header, info.st_size):
                    raise ValueError(f"{filename}: invalid {partition} image header")
            except BaseException:
                os.close(descriptor)
                raise
            sources.append((partition, descriptor, info))

        output_is_safe(output, sources)
        descriptor, temporary = tempfile.mkstemp(prefix="." + output.name + ".", dir=output.parent)
        with os.fdopen(descriptor, "w+b") as stream:
            stream.write(bytes(HEADER_SIZE))
            lines = ["MEIOU-UPGRADE 1", "product MEIOU", "chip AK3760E", "layout nor16m-v1",
                     "kind " + kind, "version " + version, "files " + str(len(names))]
            for partition, source_fd, before in sources:
                digest = hashlib.sha256()
                remaining = before.st_size
                while remaining:
                    chunk = os.read(source_fd, min(CHUNK_SIZE, remaining))
                    if not chunk:
                        raise ValueError(f"{partition}: input truncated during packaging")
                    if stream.write(chunk) != len(chunk):
                        raise OSError("short output write")
                    digest.update(chunk)
                    remaining -= len(chunk)
                if os.read(source_fd, 1) or snapshot(os.fstat(source_fd)) != snapshot(before):
                    raise ValueError(f"{partition}: input changed during packaging")
                lines.append(f"{partition} {PARTITIONS[partition][0]} {before.st_size} {digest.hexdigest()}")
            header = ("\n".join(lines) + "\nEND\n").encode("ascii")
            if len(header) >= HEADER_SIZE:
                raise ValueError("manifest exceeds header capacity")
            stream.seek(0)
            if stream.write(header.ljust(HEADER_SIZE, b"\0")) != HEADER_SIZE:
                raise OSError("short manifest write")
            stream.flush()
            os.fchmod(stream.fileno(), 0o644)
            os.fsync(stream.fileno())
            stream.seek(0)
            digest = hashlib.sha256()
            while True:
                chunk = stream.read(CHUNK_SIZE)
                if not chunk:
                    break
                digest.update(chunk)
        output_is_safe(output, sources)
        os.replace(temporary, output)
        temporary = None
        parent_fd = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            os.fsync(parent_fd)
        finally:
            os.close(parent_fd)
        return digest.hexdigest()
    finally:
        if temporary is not None:
            os.unlink(temporary)
        for _, descriptor, _ in sources:
            os.close(descriptor)
        os.close(directory_fd)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kind", required=True, choices=("app", "system"))
    parser.add_argument("--version", required=True)
    parser.add_argument("--input-dir", required=True)
    parser.add_argument("--output", required=True)
    options = parser.parse_args()
    try:
        print(build_package(options.kind, options.version, options.input_dir, options.output))
    except (OSError, ValueError) as error:
        print(f"build_package: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
