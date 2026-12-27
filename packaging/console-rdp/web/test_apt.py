# SPDX-License-Identifier: Apache-2.0
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import apt_fetch


class TestAptKeyrings(unittest.TestCase):
    def candidate(self, keyring, origin="Debian", suite="trixie"):
        target = {
            "Trusted": "yes",
            "Origin": origin,
            "Signed-By": keyring,
            "Component": "main",
            "Architecture": "amd64",
            "Codename": suite,
            "Suite": suite,
            "Filename": "/var/lib/apt/lists/example_Packages.lz4",
            "MetaKey": "main/binary-amd64/Packages",
        }
        with patch.object(Path, "is_file", return_value=True):
            return apt_fetch._url(origin, suite, "amd64", [target], "pool/main/a/a.deb", "digest")

    @patch.object(apt_fetch, "_hashes", return_value={b"digest"})
    def test_debian_archive_aliases(self, verify):
        for suffix in ("pgp", "gpg"):
            keyring = f"/usr/share/keyrings/debian-archive-keyring.{suffix}"
            self.assertEqual(self.candidate(keyring), "https://deb.debian.org/debian/pool/main/a/a.deb")
        self.assertEqual(verify.call_count, 2)

    @patch.object(apt_fetch, "_hashes", return_value=set())
    def test_debian_pgp_still_requires_verified_digest(self, verify):
        with self.assertRaises(ValueError):
            self.candidate("/usr/share/keyrings/debian-archive-keyring.pgp")
        verify.assert_called_once()

    @patch.object(apt_fetch, "_hashes", return_value={b"digest"})
    def test_other_keyrings_still_rejected(self, verify):
        with self.assertRaises(ValueError):
            self.candidate("/usr/share/keyrings/other.pgp")
        with self.assertRaises(ValueError):
            self.candidate("/usr/share/keyrings/debian-archive-keyring.pgp", "Ubuntu", "resolute")
        verify.assert_not_called()


class TestAptBatch(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.packages = {name: Path(root.name) / name for name in ("liba", "libb")}
        for path in self.packages.values():
            path.mkdir()
        self.enterContext(patch.object(apt_fetch.os, "geteuid", return_value=1000))
        self.enterContext(
            patch.object(apt_fetch, "_sources", return_value=("Debian", "trixie", "amd64", []))
        )
        self.run = self.enterContext(patch.object(apt_fetch, "_run"))
        self.verify = self.enterContext(patch.object(apt_fetch, "_url", return_value="verified"))

    @staticmethod
    def record(name, arch="amd64"):
        return (
            f"Package: {name}\nVersion: 1\nArchitecture: {arch}\n"
            f"Filename: pool/main/a/{name}.deb\nSize: 4\nSHA256: {'a' * 64}\n\n"
        ).encode()

    def test_one_query_matches_candidates_by_name(self):
        self.run.return_value = self.record("libb") + self.record("liba")

        def fetch(name, work, candidate, uri):
            self.assertEqual(candidate["Package"], name)
            self.assertEqual(uri, "verified")
            return work / "payload"

        with patch.object(apt_fetch, "_fetch", side_effect=fetch):
            result = apt_fetch.fetch_many(self.packages)
        self.assertEqual(result, {name: path / "payload" for name, path in self.packages.items()})
        self.run.assert_called_once_with(
            "/usr/bin/apt-cache", *apt_fetch._READ_ONLY, "--no-all-versions", "show", "liba", "libb"
        )
        self.assertEqual(self.verify.call_count, 2)

    def test_missing_duplicate_foreign_or_unexpected_candidates_prevent_all_downloads(self):
        for record in (b"", self.record("liba"), self.record("libb", "arm64"), self.record("libc")):
            with self.subTest(record=record), patch.object(apt_fetch, "_fetch") as download:
                self.run.return_value = self.record("liba") + record
                with self.assertRaises(RuntimeError):
                    apt_fetch.fetch_many(self.packages)
                download.assert_not_called()

    def test_signature_failure_prevents_all_downloads(self):
        self.run.return_value = self.record("liba") + self.record("libb")
        self.verify.side_effect = ["verified", ValueError("candidate outside official archives")]
        with patch.object(apt_fetch, "_fetch") as download:
            with self.assertRaisesRegex(RuntimeError, "outside official archives"):
                apt_fetch.fetch_many(self.packages)
            download.assert_not_called()

    def test_mismatched_payload_and_metadata_are_never_extracted(self):
        digest = sha256(b"good").hexdigest()
        for data, error in ((b"fake", "checksum mismatch"), (b"good", "unexpected package metadata")):
            with self.subTest(error=error), TemporaryDirectory() as work:
                def run(tool, action, *args):
                    if tool == "/usr/bin/apt-cache":
                        return self.record("liba").replace(b"a" * 64, digest.encode())
                    if action == "download-file":
                        args[1].write_bytes(data)
                        return b""
                    self.assertEqual(action, "-f")
                    return self.record("libb")

                self.run.side_effect = run
                with patch.object(apt_fetch, "_reuse", return_value=False):
                    with self.assertRaisesRegex(RuntimeError, error):
                        apt_fetch.fetch_many({"liba": Path(work)})
                self.assertFalse((Path(work) / "payload").exists())

    def test_invalid_input_rejected_before_query(self):
        path = self.packages["liba"]
        with self.assertRaises(RuntimeError):
            apt_fetch.fetch_many({"--bad": path})
        with self.assertRaises(RuntimeError):
            apt_fetch.fetch_many({"liba": path, "libb": path})
        with patch.object(apt_fetch.os, "geteuid", return_value=0), self.assertRaises(RuntimeError):
            apt_fetch.fetch_many(self.packages)
        self.assertEqual(apt_fetch.fetch_many({}), {})
        self.run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
