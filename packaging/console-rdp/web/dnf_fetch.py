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

import package_cache


LIBRARY = re.compile(r"lib[\w.+-]+\.so(?:\.[\w.+-]+)?")
TOOLS = ("dnf5", "rpm", "rpmkeys", "rpm2archive")


def _release_key(version: str) -> Path:
    # Fedora 45 moved fedora-gpg-keys to /usr/share. Only accept the
    # release-specific primary key, never a repository-supplied key.
    name = f"RPM-GPG-KEY-fedora-{version}-primary"
    for directory in ("/etc/pki/rpm-gpg", "/usr/share/pki/rpm-gpg"):
        key = Path(directory) / name
        if key.is_file():
            return key
    raise RuntimeError(f"missing {name}. Check the system fedora-gpg-keys package")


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
            # Fedora FFmpeg links libsmbclient, whose private dependencies
            # live one level deeper. Do not include arbitrary plugin trees.
            samba = len(parts) == 4 and parts[2] == "samba" and parts[3].endswith("-private-samba.so")
            if ((len(parts) != 3 and not samba) or parts[0] != "usr" or parts[1] not in ("lib", "lib64")
                    or not LIBRARY.fullmatch(parts[-1])):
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


def fetch_many(packages: dict[str, Path]) -> dict[str, Path]:
    """Download one dependency round, then verify each RPM into its own workspace."""
    if not packages:
        return {}
    release = platform.freedesktop_os_release()
    version = release.get("VERSION_ID")
    arch = platform.machine()
    if release["ID"] != "fedora" or version not in ("44", "45") or arch not in ("x86_64", "aarch64"):
        raise RuntimeError("temporary DNF downloads require Fedora 44 or 45 on x86-64 or ARM64")
    if os.geteuid() == 0 or any(
        not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9+._-]*", name) for name in packages
    ):
        raise RuntimeError("expected an unprivileged desktop user and a Fedora package name")
    packages = {name: path.resolve() for name, path in packages.items()}
    work = next(iter(packages.values()))
    if len(set(packages.values())) != len(packages) or any(
        path.parent != work.parent for path in packages.values()
    ):
        raise RuntimeError("expected separate package workspaces under one session directory")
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
    key = _release_key(version)

    def run(*args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE):
        try:
            return subprocess.run(
                args, cwd=work, env=env, stdin=stdin, stdout=stdout, stderr=subprocess.PIPE,
                timeout=120, check=True,
            )
        except subprocess.TimeoutExpired as error:
            raise RuntimeError(f"{args[0]} timed out fetching Fedora libraries") from error

    with tempfile.TemporaryDirectory(dir=cache, prefix="rpms-") as directory:
        return _verify_packages(run, packages, Path(directory), version, arch, cache, key)


def _download(run, packages, directory, arch, cache):
    # As a normal user, DNF can reuse a readable system cache. All writes,
    # including solver indexes, logs and the RPM trust database, are private.
    dnf = (
        "dnf5", "--no-plugins", "--config=/dev/null", "--quiet", "--assumeno",
        "--repo=fedora", "--repo=updates", "--setopt=optional_metadata_types=",
        f"--setopt=cachedir={cache}/metadata", f"--setopt=logdir={cache}/log",
        f"--setopt=persistdir={cache}/state",
    )
    download = ("download", f"--arch={arch}", f"--destdir={directory}", *packages)
    try:
        try:
            run(*dnf, "--setopt=cacheonly=metadata", *download)
        except subprocess.CalledProcessError as error:
            if b"cache" not in error.stderr.lower():
                raise
            _approve_metadata(cache)
            run(*dnf, *download)
    except subprocess.CalledProcessError as error:
        raise RuntimeError(
            f"DNF could not download {', '.join(packages)}. Check Fedora repositories and network access"
        ) from error


def _verify_packages(run, packages, directory, version, arch, cache, key):
    # rpmkeys normally accepts unsigned packages with valid digests. Require
    # both a signature from this Fedora release and a valid payload digest.
    db = ("--noplugins", "--dbpath", str(cache / "keys"), "--define", "_keyring rpmdb")
    verify = (*db, "--define", "_pkgverify_level all")
    expected = {f"{name} {arch}".encode(): name for name in packages}
    verified = {}
    payloads = {}

    def identify(rpm):
        run("rpmkeys", *verify, "--checksig", rpm)
        identity = run("rpm", *verify, "-qp", "--qf", "%{NAME} %{ARCH}", rpm)
        return expected.get(identity.stdout)

    keys = {name: f"fc{version}-{arch}-{name}.rpm" for name in packages}
    try:
        run("rpmkeys", *db, "--import", key)
        # RPM signatures authenticate the package but do not pin a current
        # version. Limit reuse to one hour without refreshing hits.
        for name, work in packages.items():
            rpm = work / "package.rpm"
            if package_cache.restore(keys[name], rpm, max_age=3600):
                try:
                    if identify(rpm) == name:
                        verified[name] = rpm
                except subprocess.CalledProcessError:
                    pass  # A corrupt local copy is a miss. Fresh failures below are fatal.
        missing = [name for name in packages if name not in verified]
        if missing:
            _download(run, missing, directory, arch, cache)
            files = list(directory.glob("*.rpm"))
            if len(files) != len(missing) or any(f.is_symlink() or not f.is_file() for f in files):
                raise RuntimeError("expected exactly one signed Fedora RPM per package")
            for rpm in files:
                package = identify(rpm)
                if not package or package in verified:
                    raise RuntimeError(f"unexpected RPM name or architecture for {rpm.name}")
                verified[package] = rpm
        for package, rpm in verified.items():
            work = packages[package]
            with rpm.open("rb") as source, tempfile.TemporaryFile(dir=work) as stream:
                run("rpm2archive", "-n", "-", stdin=source, stdout=stream)
                stream.seek(0)
                payloads[package] = work / "payload"
                _extract(stream, payloads[package])
        for name in missing:
            package_cache.store(keys[name], verified[name])
    except (subprocess.CalledProcessError, tarfile.TarError, OSError) as error:
        raise RuntimeError(
            "cannot verify or read the signed RPMs. Check the Fedora signing keys and mirrors"
        ) from error
    return payloads
