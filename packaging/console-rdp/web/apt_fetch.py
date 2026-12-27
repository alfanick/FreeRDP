# SPDX-License-Identifier: Apache-2.0
"""Fetch native library packages from locally cached, signed APT metadata."""

import hashlib
import os
import platform
import re
import shutil
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from email.utils import parsedate_to_datetime
from functools import cache
from pathlib import Path

import package_cache

_HELPER = "/usr/lib/apt/apt-helper"
_READ_ONLY = ("-o", "Dir::Cache::pkgcache=", "-o", "Dir::Cache::srcpkgcache=")


def _run(*args):
    env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
    try:
        return subprocess.check_output(
            args, stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env, timeout=90
        )
    except FileNotFoundError as exc:
        raise RuntimeError(f"Missing {args[0]}. Check the desktop's APT and GnuPG tools.") from exc
    except (OSError, subprocess.SubprocessError) as exc:
        raise RuntimeError(f"{args[0]} failed. Check connectivity and the signed APT indexes.") from exc


def _fields(block):
    return dict(re.findall(r"^([A-Za-z0-9-]+): (.*)$", block, re.M))


@cache
def _sources():
    info = platform.freedesktop_os_release()
    suite = info.get("UBUNTU_CODENAME") or info.get("VERSION_CODENAME")
    arch = _run("/usr/bin/dpkg", "--print-architecture").decode().strip()
    releases = {
        "ubuntu": ("noble", "resolute"),
        "linuxmint": ("noble", "resolute"),
        "debian": ("trixie",),
        "raspbian": ("trixie",),
    }
    if suite not in releases.get(info["ID"], ()) or arch not in ("amd64", "arm64"):
        raise RuntimeError("Unsupported APT release or architecture. Use a supported native package.")
    origin = "Debian" if suite == "trixie" else "Ubuntu"
    targets = _run("/usr/bin/apt-get", *_READ_ONLY, "indextargets", "Identifier: Packages")
    return origin, suite, arch, [_fields(t) for t in targets.decode().split("\n\n")]


@cache
def _hashes(path, key, origin, suite):
    # Recheck the cached signature against the distribution's own keys. A
    # third-party repository can also set Origin or use trusted=yes.
    prefix = re.sub(r"\.(lz4|gz|xz|zst|bz2)$", "", path.name).removesuffix(key.replace("/", "_"))
    release = path.with_name(prefix + "InRelease")
    keyring = f"/usr/share/keyrings/{origin.lower()}-archive-keyring.gpg"
    body = _run("/usr/bin/gpgv", "--keyring", keyring, "--output", "-", release).decode()
    fields = _fields(body)
    now = time.time()
    if (
        fields["Origin"] != origin
        or fields["Codename"] not in (suite, suite + "-updates", suite + "-security")
        or parsedate_to_datetime(fields["Date"]).timestamp() > now + 10
        or ("Valid-Until" in fields and parsedate_to_datetime(fields["Valid-Until"]).timestamp() <= now)
    ):
        raise ValueError("unexpected or expired release")
    ((checksum, size),) = re.findall(r"^ +([0-9a-f]{64}) +(\d+) " + re.escape(key) + "$", body, re.M)
    data = _run(_HELPER, "cat-file", path)
    if len(data) != int(size) or hashlib.sha256(data).hexdigest() != checksum:
        raise ValueError("package index changed")
    # Keep only the digests for this process. Never persist private indexes.
    return frozenset(re.findall(rb"\nSHA256: ([0-9a-f]{64})\n", data))


def _url(origin, suite, arch, targets, filename, digest):
    component = filename.removeprefix("pool/").removeprefix("updates/").split("/")[0]
    architectures = ("amd64", "amd64v3") if arch == "amd64" else ("arm64",)
    signed_by = {None, "", f"/usr/share/keyrings/{origin.lower()}-archive-keyring.gpg"}
    if origin == "Debian":
        # Trixie's default sources use .pgp. The .gpg alias still pins the
        # same archive keyring for gpgv when _hashes verifies InRelease.
        signed_by.add("/usr/share/keyrings/debian-archive-keyring.pgp")
    for target in targets:
        if (
            target.get("Trusted") != "yes"
            or target.get("Origin") != origin
            or target.get("Signed-By") not in signed_by
            or target.get("Component") != component
            or target.get("Architecture") not in architectures
            or target.get("Codename") not in (suite, suite + "-updates", suite + "-security")
        ):
            continue
        path = Path(target["Filename"])
        key = target["MetaKey"]
        if path.parent != Path("/var/lib/apt/lists") or not path.is_file():
            continue
        if digest.encode() not in _hashes(path, key, origin, suite):
            continue
        # Always use the official distribution origin, even with a local mirror.
        if origin == "Debian":
            repo = "debian-security" if target["Codename"].endswith("-security") else "debian"
            return f"https://deb.debian.org/{repo}/{filename}"
        if arch == "arm64":
            return f"https://ports.ubuntu.com/ubuntu-ports/{filename}"
        host = "security" if target["Suite"].endswith("-security") else "archive"
        return f"https://{host}.ubuntu.com/ubuntu/{filename}"
    raise ValueError("candidate outside official archives")


def _reuse(directory, package, arch, size, digest, archive):
    # APT may have already fetched the candidate for a pending update. File
    # names vary with epochs, so match the signed digest before reusing it.
    for path in directory.glob(f"{package}_*_{arch}.deb"):
        try:
            if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
                continue
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() == digest:
                    stream.seek(0)
                    with archive.open("xb") as output:
                        shutil.copyfileobj(stream, output)
                    return True
        except PermissionError:
            continue
    return False


def _candidates(packages):
    # Without a persistent pkgcache, apt-cache rereads the entire index per
    # invocation. Ask once for the current wave of missing dependencies.
    origin, suite, arch, targets = _sources()
    output = _run("/usr/bin/apt-cache", *_READ_ONLY, "--no-all-versions", "show", *packages)
    candidates = {}
    for record in output.decode().strip().split("\n\n"):
        candidate = _fields(record)
        package = candidate["Package"]
        filename, digest = candidate["Filename"], candidate["SHA256"]
        if (
            package not in packages
            or package in candidates
            or candidate["Architecture"] != arch
            or not re.fullmatch(r"pool/[a-z0-9-]+/[a-zA-Z0-9.+~_/-]+\.deb", filename)
            or ".." in filename.split("/")
            or not re.fullmatch("[0-9a-f]{64}", digest)
        ):
            raise ValueError("invalid candidate")
        uri = _url(origin, suite, arch, targets, filename, digest)
        candidates[package] = (candidate, uri)
    if missing := packages.keys() - candidates.keys():
        raise ValueError("missing APT candidate for " + ", ".join(sorted(missing)))
    return candidates


def _matches(archive, digest):
    with archive.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest() == digest


def _fetch(package, work, candidate, uri):
    try:
        arch, digest = candidate["Architecture"], candidate["SHA256"]
        archive, payload = work / "package.deb", work / "payload"
        if any(work.iterdir()):
            raise ValueError("expected a fresh scratch directory")
        size = int(candidate["Size"])
        key = f"{package}_{arch}.deb"
        cached = package_cache.restore(key, archive, size=size)
        if cached and not _matches(archive, digest):
            archive.unlink()
            cached = False
        download = not cached and not _reuse(
            Path("/var/cache/apt/archives"), package, arch, size, digest, archive
        )
        if download:
            _run(_HELPER, "download-file", uri, archive, "SHA256:" + digest)
        if archive.stat().st_size != size:
            raise ValueError("unexpected package size")
        if not cached and not _matches(archive, digest):
            raise ValueError("package checksum mismatch")
        fields = ("Package", "Version", "Architecture")
        metadata = _fields(_run("/usr/bin/dpkg-deb", "-f", archive, *fields).decode())
        if any(metadata[field] != candidate[field] for field in fields):
            raise ValueError("unexpected package metadata")
        _run("/usr/bin/dpkg-deb", "-x", archive, payload)
        if download:
            package_cache.store(key, archive)
        return payload
    except (KeyError, ValueError, OSError, RuntimeError) as exc:
        raise RuntimeError(
            f"Cannot verify or download {package} ({exc}). Check official APT sources or install {package} manually."
        ) from exc


def fetch_many(packages: dict[str, Path]) -> dict[str, Path]:
    """Verify a wave of APT candidates, then unpack into separate scratch directories."""
    if not packages:
        return {}
    if os.geteuid() == 0 or any(
        not re.fullmatch(r"[a-z0-9][a-z0-9+.-]+", name) for name in packages
    ):
        raise RuntimeError("Expected an unprivileged desktop user and a native APT package name.")
    if len({path.resolve() for path in packages.values()}) != len(packages):
        raise RuntimeError("Expected separate scratch directories for each package.")
    try:
        # Verify serially so workers never duplicate index decompression or
        # signature checks. Only transfer and extraction run in parallel.
        candidates = _candidates(packages)
    except (KeyError, ValueError, OSError, RuntimeError) as exc:
        raise RuntimeError(
            f"Cannot verify APT candidates ({exc}). Check official APT sources or install "
            + ", ".join(packages)
            + " manually."
        ) from exc
    with ThreadPoolExecutor(max_workers=3) as pool:
        pending = {
            pool.submit(_fetch, name, work, *candidates[name]): name
            for name, work in packages.items()
        }
        try:
            return {pending[job]: job.result() for job in as_completed(pending)}
        finally:
            for job in pending:
                job.cancel()
