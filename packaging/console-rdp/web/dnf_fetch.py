# SPDX-License-Identifier: Apache-2.0
"""Temporary Fedora library downloads. No transactions, scriptlets or system cache updates."""

import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import subprocess
import tarfile
import tempfile


LIBRARY = re.compile(r"lib[\w.+-]+\.so(?:\.[\w.+-]+)?")
TOOLS = ("dnf5", "rpm", "rpmkeys", "rpm2archive")


def _approve_metadata(cache):
    marker = cache / "metadata-approved"
    if marker.exists():
        raise RuntimeError("the refreshed Fedora indexes could not supply this package")
    try:
        with open("/dev/tty", "w", encoding="utf-8") as out, open("/dev/tty", encoding="utf-8") as tty:
            print(
                "No usable cached Fedora indexes. Download temporary indexes "
                "(about 50 MiB for this share)? [y/N] ",
                end="", file=out, flush=True,
            )
            accepted = tty.readline().strip().lower() in ("y", "yes")
    except OSError as error:
        raise RuntimeError("Fedora indexes are unavailable. Run in a terminal to approve a temporary download") from error
    if not accepted:
        raise RuntimeError("Fedora index download declined")
    marker.touch(mode=0o600, exist_ok=False)


def _extract(stream, root):
    # Never extract an RPM tree. Copy only regular libraries and same-directory
    # SONAME aliases whose targets are among those files, ignoring build IDs.
    aliases = []
    root.mkdir(mode=0o700)
    with tarfile.open(fileobj=stream, mode="r|") as archive:
        for entry in archive:
            parts = PurePosixPath(entry.name).parts
            if (len(parts) != 3 or parts[0] != "usr" or parts[1] not in ("lib", "lib64")
                    or not LIBRARY.fullmatch(parts[2])):
                continue
            path = root.joinpath(*parts)
            if entry.isreg():
                path.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(entry) as source, path.open("xb") as target:
                    shutil.copyfileobj(source, target)
            elif entry.issym() and LIBRARY.fullmatch(entry.linkname):
                aliases.append((path, entry.linkname))
    for path, name in aliases:
        target = path.with_name(name)
        if target.is_file() and not target.is_symlink():
            path.symlink_to(name)


def fetch(package: str, work: Path) -> Path:
    """Use a private scratch directory per package and one metadata cache per share."""
    release = platform.freedesktop_os_release()
    version = release.get("VERSION_ID")
    arch = platform.machine()
    if release["ID"] != "fedora" or version not in ("44", "45") or arch not in ("x86_64", "aarch64"):
        raise RuntimeError("temporary DNF downloads require Fedora 44 or 45 on x86-64 or ARM64")
    if os.geteuid() == 0 or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9+._-]*", package):
        raise RuntimeError("expected an unprivileged desktop user and a Fedora package name")
    work = work.resolve()
    # The launcher groups package directories under a private session root.
    # Keep a standalone caller's cache local if its parent is shared (/tmp).
    parent = work.parent.stat()
    private = parent.st_uid == os.geteuid() and not parent.st_mode & 0o077
    cache = (work.parent if private else work) / "dnf-cache"
    cache.mkdir(mode=0o700, exist_ok=True)
    env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "HOME": str(cache), "TMPDIR": str(work)}
    for tool in TOOLS:
        if not shutil.which(tool, path=env["PATH"]):
            raise RuntimeError(f"{tool} is required for temporary Fedora library downloads")
    key = Path(f"/etc/pki/rpm-gpg/RPM-GPG-KEY-fedora-{version}-primary")
    if not key.is_file():
        raise RuntimeError(f"missing {key}. Check the system fedora-gpg-keys package")

    def run(*args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE):
        try:
            return subprocess.run(
                args, cwd=work, env=env, stdin=stdin, stdout=stdout, stderr=subprocess.PIPE,
                timeout=120, check=True,
            )
        except subprocess.TimeoutExpired as error:
            raise RuntimeError(f"{args[0]} timed out while fetching {package}") from error

    # As a normal user, DNF can reuse a readable system cache. All writes,
    # including solver indexes, logs and the RPM trust database, are private.
    dnf = (
        "dnf5", "--no-plugins", "--config=/dev/null", "--quiet", "--assumeno",
        "--repo=fedora", "--repo=updates", "--setopt=optional_metadata_types=",
        f"--setopt=cachedir={cache}/metadata", f"--setopt=logdir={cache}/log",
        f"--setopt=persistdir={cache}/state",
    )
    download = ("download", f"--arch={arch}", f"--destdir={work}", package)
    try:
        try:
            run(*dnf, "--setopt=cacheonly=metadata", *download)
        except subprocess.CalledProcessError as error:
            if b"cache" not in error.stderr.lower():
                raise
            _approve_metadata(cache)
            run(*dnf, *download)
    except subprocess.CalledProcessError as error:
        raise RuntimeError(f"DNF could not download {package}. Check Fedora repositories and network access") from error

    files = list(work.glob("*.rpm"))
    if len(files) != 1 or files[0].is_symlink() or not files[0].is_file():
        raise RuntimeError(f"expected exactly one Fedora RPM for {package}")
    rpm = files[0]
    # rpmkeys normally accepts unsigned packages with valid digests. Require
    # both a signature from this Fedora release and a valid payload digest.
    db = ("--noplugins", "--dbpath", str(cache / "keys"), "--define", "_keyring rpmdb")
    verify = (*db, "--define", "_pkgverify_level all")
    root = work / "payload"
    try:
        run("rpmkeys", *db, "--import", key)
        run("rpmkeys", *verify, "--checksig", rpm)
        identity = run("rpm", *verify, "-qp", "--qf", "%{NAME} %{ARCH}", rpm)
        if identity.stdout != f"{package} {arch}".encode():
            raise RuntimeError(f"unexpected RPM name or architecture for {package}")
        with rpm.open("rb") as source, tempfile.TemporaryFile(dir=work) as stream:
            run("rpm2archive", "-n", "-", stdin=source, stdout=stream)
            stream.seek(0)
            _extract(stream, root)
    except (subprocess.CalledProcessError, tarfile.TarError, OSError) as error:
        raise RuntimeError(
            f"cannot verify or read the signed RPM for {package}. Check the Fedora signing keys and mirrors"
        ) from error
    return root
