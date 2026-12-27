#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fill missing SONAMEs from the signed build inventory without installing packages."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
# The runtime loader, C runtime, system services and drivers belong to the host.
HOST = re.compile(
    r"^lib(?:c|m|dl|rt|pthread|stdc\+\+|gcc_s|systemd|nss_\w+|GL\w*|EGL|vulkan|drm\w*|cuda|nvidia\w*|va(?:-\w+)?)\.so\."
)

# FFmpeg can need the userspace VA and Vulkan loaders or GLU utility even when it
# runs entirely in software. Never import driver plugins from those packages.
USERSPACE = {"libGLU.so.1", "libva.so.2", "libva-drm.so.2", "libva-x11.so.2", "libva-wayland.so.2", "libvulkan.so.1"}


def missing(binaries, fallback):
    path = os.pathsep.join(filter(None, (str(fallback), os.getenv("LD_LIBRARY_PATH"))))
    check = subprocess.run(
        ["ldd", *binaries],
        text=True,
        capture_output=True,
        timeout=20,
        env=dict(os.environ, LC_ALL="C", LD_LIBRARY_PATH=path),
    )
    names = set(re.findall(r"^\s*(\S+)\s+=> not found\s*$", check.stdout, re.M))
    if check.returncode and not names:
        raise RuntimeError("cannot inspect the selected backend's libraries")
    return names


def library(root, name):
    # Prefer the normal ABI over any optional glibc-hwcaps variants.
    for candidate in sorted(root.rglob(name), key=lambda file: len(file.parts)):
        if "glibc-hwcaps" in candidate.parts:
            continue
        path = candidate.resolve()
        if path.is_relative_to(root) and path.is_file():
            return path
    raise RuntimeError(f"the distribution package does not supply {name}")


def resolve(binaries, fallback, owners, fetch_many):
    downloaded = {}
    while names := missing(binaries, fallback):
        for name in sorted(names):
            package = owners.get(name, "")
            if (
                (HOST.match(name) and name not in USERSPACE)
                or not re.fullmatch(r"lib[\w.+-]+", name)
                or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9+._-]*", package)
                or os.path.lexists(fallback / name)
            ):
                raise RuntimeError(
                    f"cannot supply {name} temporarily. Check your system libraries first"
                )
        # Validate the entire wave before asking a package manager for
        # anything. A package can supply more than one missing library.
        pending = {}
        for name in sorted(names):
            package = owners[name]
            if package not in downloaded and package not in pending:
                pending[package] = Path(tempfile.mkdtemp(dir=fallback.parent, prefix="pkg-"))
        if pending:
            detail = ", ".join(pending) if len(pending) <= 3 else f"{len(pending)} packages"
            print(f"Fetching {detail} (temporary, no install)…", file=sys.stderr)
            downloaded.update(fetch_many(pending))
        for name in sorted(names):
            package = owners[name]
            # Only the requested name becomes visible to the dynamic loader.
            shutil.copyfile(library(downloaded[package], name), fallback / name)


if __name__ == "__main__":
    sys.path.insert(0, str(HERE))
    from fetch import fetch_many

    try:
        resolve(
            sys.argv[1:],
            Path.cwd() / "fallback",
            json.loads((HERE / "libraries.json").read_text()),
            fetch_many,
        )
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"console-rdp-web: {error}")
