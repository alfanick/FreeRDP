# SPDX-License-Identifier: Apache-2.0
import io
import os
from pathlib import Path
import subprocess
import tarfile
import time
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

import dnf_fetch


class TestFedoraKeys(unittest.TestCase):
    def test_primary_key_locations(self):
        for version, prefix in (("44", "/etc"), ("45", "/usr/share")):
            key = Path(f"{prefix}/pki/rpm-gpg/RPM-GPG-KEY-fedora-{version}-primary")
            with self.subTest(version=version), patch.object(Path, "is_file", lambda path: path == key):
                self.assertEqual(dnf_fetch._release_key(version), key)

    def test_no_other_release_or_key(self):
        others = {
            Path("/etc/pki/rpm-gpg/RPM-GPG-KEY-fedora-44-primary"),
            Path("/usr/share/pki/rpm-gpg/RPM-GPG-KEY-fedora-45-secondary"),
        }
        with patch.object(Path, "is_file", lambda path: path in others):
            with self.assertRaisesRegex(RuntimeError, "fedora-gpg-keys"):
                dnf_fetch._release_key("45")


class TestFedoraBatch(unittest.TestCase):
    def setUp(self):
        self.enterContext(patch.dict(os.environ, CONSOLE_RDP_PACKAGE_CACHE=""))
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = {name: Path(tmp.name) / name for name in ("a", "b")}
        for path in self.work.values():
            path.mkdir()
        self.headers = {"x.rpm": b"b x86_64", "y.rpm": b"a x86_64"}
        self.commands = []

    def run_command(self, args, **kwargs):
        self.commands.append(args)
        if args[0] == "dnf5":
            root = Path(next(arg.split("=", 1)[1] for arg in args if arg.startswith("--destdir=")))
            for name, data in self.headers.items():
                (root / name).write_bytes(data)
        elif args[0] == "rpm":
            return Mock(stdout=args[-1].read_bytes())
        elif "--checksig" in args and (self.bad_signature or args[-1].read_bytes() == b"corrupt"):
            raise subprocess.CalledProcessError(1, args)

    def fetch(self, bad_signature=False):
        self.bad_signature = bad_signature
        with (
            patch("platform.freedesktop_os_release", return_value={"ID": "fedora", "VERSION_ID": "45"}),
            patch("platform.machine", return_value="x86_64"),
            patch("os.geteuid", return_value=1000),
            patch("shutil.which", return_value=True),
            patch.object(dnf_fetch, "_release_key", return_value=Path("key")),
            patch.object(dnf_fetch, "_extract"),
            patch("subprocess.run", side_effect=self.run_command),
        ):
            return dnf_fetch.fetch_many(self.work)

    def test_single_download_checks_every_package(self):
        self.assertEqual(self.fetch(), {name: path / "payload" for name, path in self.work.items()})
        downloads = [cmd for cmd in self.commands if cmd[0] == "dnf5"]
        self.assertEqual(len(downloads), 1)
        self.assertEqual(downloads[0][-2:], ("a", "b"))
        checks = [cmd for cmd in self.commands if "--checksig" in cmd]
        self.assertEqual(len(checks), 2)
        self.assertTrue(all("_pkgverify_level all" in cmd for cmd in checks))

    def test_rejected_before_extraction(self):
        for header in (b"a x86_64", b"b aarch64", b"other x86_64", None):
            with self.subTest(header=header), self.assertRaises(RuntimeError):
                if header:
                    self.headers["x.rpm"] = header
                else:
                    del self.headers["x.rpm"]
                self.fetch()
        self.assertFalse(any(cmd[0] == "rpm2archive" for cmd in self.commands))

    def test_bad_signature(self):
        with self.assertRaisesRegex(RuntimeError, "verify"):
            self.fetch(bad_signature=True)
        self.assertFalse(any(cmd[0] == "rpm2archive" for cmd in self.commands))

    def test_rpm_cache_rechecks_signature_and_identity_without_refreshing_age(self):
        with TemporaryDirectory() as tmp, patch.dict(os.environ, CONSOLE_RDP_PACKAGE_CACHE=tmp):
            self.fetch()
            a = Path(tmp) / "fc45-x86_64-a.rpm"
            b = Path(tmp) / "fc45-x86_64-b.rpm"
            self.assertEqual(set(Path(tmp).iterdir()), {a, b})
            old = time.time() - 3500
            os.utime(a, (old, old))
            self.commands.clear()
            self.fetch()
            self.assertFalse(any(cmd[0] == "dnf5" for cmd in self.commands))
            self.assertEqual(sum("--checksig" in cmd for cmd in self.commands), 2)
            self.assertEqual(sum(cmd[0] == "rpm" for cmd in self.commands), 2)
            self.assertAlmostEqual(a.stat().st_mtime, old, places=5)

            # Keep the valid b package. Re-fetch only the invalid a copy.
            self.headers = {"y.rpm": b"a x86_64"}
            for state in ("expired", "future", "corrupt", "wrong package", "wrong arch"):
                with self.subTest(state=state):
                    self.commands.clear()
                    if state in ("expired", "future"):
                        stamp = time.time() + (-3601 if state == "expired" else 60)
                        os.utime(a, (stamp, stamp))
                    else:
                        a.write_bytes({"corrupt": b"corrupt", "wrong package": b"b x86_64",
                                       "wrong arch": b"a aarch64"}[state])
                    self.fetch()
                    (download,) = (cmd for cmd in self.commands if cmd[0] == "dnf5")
                    self.assertEqual(download[-1], "a")
                    self.assertNotIn("b", download)
                    self.assertEqual(a.read_bytes(), b"a x86_64")

    def test_cache_miss_does_not_hide_download_signature_failure(self):
        with TemporaryDirectory() as tmp, patch.dict(os.environ, CONSOLE_RDP_PACKAGE_CACHE=tmp):
            corrupt = Path(tmp) / "fc45-x86_64-a.rpm"
            corrupt.write_bytes(b"corrupt")
            with self.assertRaisesRegex(RuntimeError, "verify"):
                self.fetch(bad_signature=True)
            self.assertEqual(sum(cmd[0] == "dnf5" for cmd in self.commands), 1)
            self.assertFalse(any(cmd[0] == "rpm2archive" for cmd in self.commands))
            self.assertEqual(corrupt.read_bytes(), b"corrupt")

    def test_private_samba_libraries_only(self):
        archive = io.BytesIO()
        good = "usr/lib64/samba/libcli-smb-common-private-samba.so"
        with tarfile.open(mode="w", fileobj=archive) as tar:
            for name in (
                good,
                "usr/lib64/samba/libplugin.so",
                "usr/lib64/other/libcli-smb-common-private-samba.so",
                "usr/lib64/samba/../libescape-private-samba.so",
            ):
                tar.addfile(tarfile.TarInfo(name))
        archive.seek(0)
        root = self.work["a"] / "payload"
        dnf_fetch._extract(archive, root)
        self.assertEqual([path.relative_to(root) for path in root.rglob("*.so")], [Path(good)])


if __name__ == "__main__":
    unittest.main()
