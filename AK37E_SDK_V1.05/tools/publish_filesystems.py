#!/usr/bin/env python3
"""Publish one completed NOR filesystem build while make_image.sh holds the SDK lock."""

import os
from contextlib import ExitStack
from pathlib import Path
import shutil
import stat
import sys
import tempfile


FILESYSTEMS = ("root.sqsh4", "usr.sqsh4", "app.sqsh4", "config.jffs2", "data.jffs2")


def publish(sdk):
    sources = [sdk / "rootfs" / name for name in FILESYSTEMS]
    for source in sources:
        info = source.lstat()
        # mkfs.jffs2 legitimately emits zero bytes for an empty data directory.
        if not stat.S_ISREG(info.st_mode) or (source.suffix == ".sqsh4" and not info.st_size):
            raise ValueError(f"invalid generated filesystem: {source}")

    with ExitStack() as stack:
        pending = []
        for directory in (sdk / "image", sdk / "upgrade/platform", sdk / "tools/burntool"):
            stage = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix=".fs-publish-", dir=directory)))
            for source in sources:
                target = directory / source.name
                output = stage / source.name
                backup = None
                if os.path.lexists(target):
                    if not stat.S_ISREG(target.lstat().st_mode):
                        raise ValueError(f"filesystem destination is not a regular file: {target}")
                    backup = stage / (source.name + ".previous")
                    shutil.copy2(target, backup)
                shutil.copy2(source, output)
                if backup is not None:
                    shutil.copymode(target, output)
                pending.append((output, target, backup))

        # All files are staged on their destination filesystems before the first rename.
        installed = []
        try:
            for output, target, backup in pending:
                os.replace(output, target)
                installed.append((target, backup))
        except BaseException:
            for target, backup in reversed(installed):
                if backup is None:
                    target.unlink()
                else:
                    os.replace(backup, target)
            raise


if __name__ == "__main__":
    try:
        publish(Path(sys.argv[1]))
    except (OSError, ValueError) as exc:
        sys.exit(f"Cannot publish NOR filesystems: {exc}")
