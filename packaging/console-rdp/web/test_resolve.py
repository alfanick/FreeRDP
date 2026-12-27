# SPDX-License-Identifier: Apache-2.0
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

import apt_fetch
import resolve


class TestRuntime(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.fallback = Path(root.name) / "fallback"
        self.fallback.mkdir()

    def test_apt_cache_requires_exact_signed_digest(self):
        destination = self.fallback.parent / "package.deb"
        package = self.fallback / "libfoo_2%3a1.5-0_amd64.deb"
        args = (self.fallback, "libfoo", "amd64", 4, sha256(b"good").hexdigest(), destination)
        package.write_bytes(b"fake")
        self.assertFalse(apt_fetch._reuse(*args))
        self.assertFalse(destination.exists())
        package.write_bytes(b"good")
        self.assertTrue(apt_fetch._reuse(*args))
        self.assertEqual(destination.read_bytes(), b"good")

    def test_no_missing_libraries(self):
        download = Mock()
        with patch.object(resolve, "missing", return_value=set()):
            resolve.resolve([], self.fallback, {}, download)
        download.assert_not_called()

    def test_fetch_once_for_indirect_dependencies(self):
        def fetch(packages):
            root = packages["example"] / "payload"
            root.mkdir()
            for name in ["liba.so.1", "libb.so.1", "libunused.so.2"]:
                (root / name).write_bytes(b"fixture")
            return {"example": root}

        download = Mock(side_effect=fetch)
        owners = {"liba.so.1": "example", "libb.so.1": "example"}
        with patch.object(
            resolve, "missing", side_effect=[{"liba.so.1"}, {"libb.so.1"}, set()]
        ):
            resolve.resolve([], self.fallback, owners, download)
        download.assert_called_once()
        self.assertEqual(
            sorted(p.name for p in self.fallback.iterdir()), sorted(owners)
        )

    def test_one_batch_per_wave(self):
        owners = {"libva-drm.so.2": "one", "libva.so.2": "one", "libGLU.so.1": "two"}

        def batch(packages):
            self.assertEqual(set(packages), {"one", "two"})
            for name, owner in owners.items():
                (packages[owner] / name).write_bytes(b"fixture")
            return packages

        download = Mock(side_effect=batch)
        with patch.object(resolve, "missing", side_effect=[set(owners), set()]):
            resolve.resolve([], self.fallback, owners, download)
        download.assert_called_once()
        self.assertEqual(sorted(p.name for p in self.fallback.iterdir()), sorted(owners))

    def test_no_untrusted_or_host_packages(self):
        for name in [
            "libunknown.so.1",
            "libc.so.6",
            "libdrm.so.2",
            "libGL.so.1",
            "libva-other.so.2",
            "iHD_drv_video.so",
            "libbad/../../file",
            "libbad.so.1",
        ]:
            download = Mock()
            with (
                patch.object(resolve, "missing", return_value={name}),
                self.assertRaises(RuntimeError),
            ):
                owners = {name: "fixture"} if "unknown" not in name else {}
                if name == "libbad.so.1":
                    owners[name] = "--unsafe"
                resolve.resolve([], self.fallback, owners, download)
            download.assert_not_called()

    def test_reject_external_symlinks(self):
        (self.fallback / "liba.so.1").symlink_to("/etc/os-release")
        with self.assertRaises(RuntimeError):
            resolve.library(self.fallback, "liba.so.1")


if __name__ == "__main__":
    unittest.main()
