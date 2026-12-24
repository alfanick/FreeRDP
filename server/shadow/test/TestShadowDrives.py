#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Smoke test for an isolated X11 Shadow test session with a redirected folder.

Use a fresh test directory on a filesystem supporting sparse files. On the
client, run "python3 TestShadowDrives.py prepare /tmp/new-fixture" and add
"/drive:rdptest,/tmp/new-fixture" to the test xfreerdp command. Connect to
a server with FREERDP_SHADOW_DRIVES=1. On the server, run
"python3 TestShadowDrives.py verify /path/to/rdp-drives-XXXXXX" with the
mount path printed in its log. Verification only reads from the mount.
"""

import argparse
import os
from pathlib import Path

PAYLOAD = bytes(range(256)) * 3001
NESTED = Path("Folder 1") / "跳-ä.txt"
OFFSET = (1 << 32) + 123


def prepare(directory):
    directory.mkdir(mode=0o700)  # Fail if it already exists.
    (directory / NESTED.parent).mkdir()
    (directory / NESTED).write_bytes(b"nested")
    (directory / "empty").touch()
    (directory / "data.bin").write_bytes(PAYLOAD)
    with (directory / "sparse.bin").open("xb") as file:
        file.seek(OFFSET)
        file.write(b"end")


def verify(mount):
    if not mount.is_mount() or not (os.statvfs(mount).f_flag & os.ST_RDONLY):
        raise RuntimeError("Expected a read-only mount point")
    (drive,) = mount.glob("rdptest-*")
    if set(drive.iterdir()) != {
        drive / name for name in ["Folder 1", "empty", "data.bin", "sparse.bin"]
    }:
        raise RuntimeError("Unexpected directory contents")
    if (drive / NESTED).read_bytes() != b"nested":
        raise RuntimeError("Nested UTF-8 file mismatch")
    if (drive / "empty").stat().st_size != 0 or (drive / "empty").read_bytes():
        raise RuntimeError("Expected an empty file")
    with (drive / "data.bin").open("rb") as file:
        if file.read(len(PAYLOAD) + 1) != PAYLOAD:
            raise RuntimeError("Multi-request read mismatch")
    with (drive / "sparse.bin").open("rb") as file:
        file.seek(OFFSET - 1)
        if file.read(5) != b"\0end":
            raise RuntimeError("Read at a 64-bit offset failed")
    print("Read-only RDPDR smoke test passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "verify"))
    parser.add_argument("path", type=Path)
    args = parser.parse_args()
    (prepare if args.action == "prepare" else verify)(args.path)
