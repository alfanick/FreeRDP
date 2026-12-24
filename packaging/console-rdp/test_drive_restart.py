#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run as a regular user with python3 -B packaging/console-rdp/test_drive_restart.py."""

import ctypes
import errno
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from test_setup import installer


def main():
    namespace = os.readlink("/proc/self/ns/mnt")
    if len(sys.argv) == 1 and os.getuid() != 0:
        os.execvp("unshare", ["unshare", "-Urm", sys.executable, "-B", __file__, namespace])
    if len(sys.argv) != 2 or sys.argv[1] == namespace or os.geteuid() != 0:
        raise SystemExit("Run as a regular user with private user and mount namespaces available.")
    with tempfile.TemporaryDirectory() as root:
        runtime = Path(root)
        link = runtime / "rdp-drives"
        target = runtime / "rdp-drives-AbC012"
        target.mkdir(mode=0o700)
        link.symlink_to(target)

        # Create an actual FUSE superblock in this private namespace. Closing
        # its only descriptor reproduces SIGTERM of Shadow and fusermount3.
        lib = ctypes.CDLL(None, use_errno=True)
        fd = os.open("/dev/fuse", os.O_RDWR)
        held = None
        try:
            options = f"fd={fd},rootmode=40000,user_id=0,group_id=0,default_permissions"
            if lib.mount(b"rdp-drives", os.fsencode(target), b"fuse", 14, options.encode()):
                raise OSError(ctypes.get_errno(), "Could not mount the isolated FUSE fixture")
            held = os.open(target, os.O_PATH | os.O_DIRECTORY)
        finally:
            os.close(fd)
        try:
            try:
                target.lstat()
            except OSError as error:
                assert error.errno == errno.ENOTCONN
            else:
                raise AssertionError("Expected a disconnected FUSE mount")
            installer.recover_drive_mount(root)
            assert target.is_dir() and not target.is_mount()
            assert link.readlink() == target
            # This is the stale directory case exercised in TestShadowPerformance.py.
            target.rmdir()
            link.unlink()
        finally:
            if held is not None:
                os.close(held)
            if os.fsencode(target) in Path("/proc/self/mountinfo").read_bytes():
                subprocess.run(["fusermount3", "-u", target], check=False)
        print("Disconnected FUSE drive recovered in private mount namespace.")


if __name__ == "__main__":
    main()
