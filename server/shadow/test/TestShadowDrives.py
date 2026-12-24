#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Smoke test for an isolated X11 Shadow test session with a redirected folder.

Use a fresh test directory on a filesystem supporting sparse files. On the
client, run "python3 TestShadowDrives.py prepare /tmp/new-fixture" and add
"/drive:rdptest,/tmp/new-fixture" to the test xfreerdp command. Connect to
a server with FREERDP_SHADOW_DRIVES=1. On the server, run
"python3 TestShadowDrives.py verify /path/to/rdp-drives-XXXXXX" with the
mount path printed in its log. For FREERDP_SHADOW_DRIVES=rw use verify-rw
instead. The latter creates and removes a fresh temporary subtree exclusively
inside the dedicated rdptest fixture.
"""

import argparse
import errno
import secrets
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


def test_write(drive):
    folder = drive / ("probe-" + secrets.token_hex(10))
    folder.mkdir()
    source = folder / "ä.bin"
    target = folder / "renamed.bin"
    with source.open("xb") as file:
        file.write(PAYLOAD)
    if source.read_bytes() != PAYLOAD:
        raise RuntimeError("Write mismatch")
    with source.open("r+b") as file:
        file.seek(123)
        file.write(b"abc")
        file.truncate(1024)
    with source.open("ab") as file:
        file.write(b"suffix")
    expected = PAYLOAD[:123] + b"abc" + PAYLOAD[126:1024] + b"suffix"
    if source.read_bytes() != expected:
        raise RuntimeError("Modify, truncate or append mismatch")
    try:
        folder.rmdir()
    except OSError as error:
        if error.errno != errno.ENOTEMPTY:
            raise
    else:
        raise RuntimeError("Removed a non-empty directory")
    source.rename(target)
    if target.read_bytes() != expected or source.exists():
        raise RuntimeError("Rename mismatch")
    source.write_bytes(b"replacement")
    source.replace(target)
    if target.read_bytes() != b"replacement":
        raise RuntimeError("Replacement mismatch")
    target.unlink()
    folder.rmdir()
    if folder.exists():
        raise RuntimeError("Directory removal failed")


def verify(mount, writable):
    if not mount.is_mount() or bool(os.statvfs(mount).f_flag & os.ST_RDONLY) == writable:
        raise RuntimeError("Expected a mount with the requested read/write mode")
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
    if writable:
        test_write(drive)
    print("Read-write" if writable else "Read-only", "RDPDR smoke test passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "verify", "verify-rw"))
    parser.add_argument("path", type=Path)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.path)
    else:
        verify(args.path, args.action == "verify-rw")
