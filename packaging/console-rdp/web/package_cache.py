# SPDX-License-Identifier: Apache-2.0
"""Optional per-user archive copies. Callers verify packages in session scratch."""

from contextlib import suppress
import os
from pathlib import Path
import shutil
import stat
import tempfile
import time


def _copy(key, archive, *, save=False, max_age=None, size=None):
    root = os.environ.get("CONSOLE_RDP_PACKAGE_CACHE")
    if not root or Path(key).name != key or Path(key).suffix not in (".deb", ".rpm"):
        return False
    directory = Path(root)
    temporary = None
    try:
        info = directory.lstat()
        if (
            not directory.is_absolute() or not stat.S_ISDIR(info.st_mode)
            or info.st_uid != os.getuid() or info.st_mode & 0o077
        ):
            return False
        cached = directory / key
        source, destination = (archive, cached) if save else (cached, archive)
        # Open once, without following links or blocking on a FIFO. Verify
        # the private copy separately before using any of its contents.
        with os.fdopen(os.open(source, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as stream:
            info = os.fstat(stream.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid():
                return False
            if size is not None and info.st_size != size:
                return False
            if max_age is not None and not 0 <= time.time() - info.st_mtime < max_age:
                return False
            with tempfile.NamedTemporaryFile(
                dir=destination.parent, suffix=destination.suffix, delete=False
            ) as target:
                temporary = Path(target.name)
                shutil.copyfileobj(stream, target)
        temporary.replace(destination)
        return True
    except OSError:
        # Unavailable or full caches must never prevent a normal download.
        if temporary:
            with suppress(OSError):
                temporary.unlink(missing_ok=True)
        return False


def restore(key, archive, *, max_age=None, size=None):
    return _copy(key, archive, max_age=max_age, size=size)


def store(key, archive):
    _copy(key, archive, save=True)
