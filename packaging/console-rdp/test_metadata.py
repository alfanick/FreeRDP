#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the packaging inputs without building or launching a desktop."""

from datetime import date
import gzip
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from xml.etree import ElementTree as ET

import metadata as m


def output(*cmd, **kwargs):
    return subprocess.check_output(cmd, text=True, **kwargs).strip()


class PackageMetadata(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)

    def test_history(self):
        versions = [item["version"] for item in m.HISTORY]
        self.assertEqual(versions[0], m.VERSION)
        self.assertEqual(versions, sorted(set(versions), key=m.number, reverse=True))
        dates = [date.fromisoformat(item["date"]) for item in m.HISTORY]
        self.assertEqual(dates, sorted(dates, reverse=True))
        for item in m.HISTORY:
            self.assertTrue(item["changes"])
            notes = m.DOCS / "releases" / f"console-rdp-v{item['version']}.md"
            self.assertTrue(notes.read_text().startswith("# Console RDP " + item["version"]))
        self.assertEqual(m.history(m.WEB)[-1]["version"], "0.7.0")

    def test_update(self):
        target = self.root / "update.json"
        m.main("update", str(target))
        report = json.loads(target.read_bytes())
        self.assertEqual(report["schema"], 1)
        self.assertEqual(report["version"], report["releases"][0]["version"])
        self.assertEqual(report["release"], report["releases"][0]["notes"])
        self.assertEqual(report["packages"][m.CORE]["maintainer"], report["maintainer"])
        self.assertEqual(report["upstream"]["commit"], (m.BASE / "UPSTREAM").read_text().split()[1])
        self.assertTrue(report["upgrade"]["match_package_revision"])
        for unit in report["upgrade"]["user_units"]:
            self.assertTrue((m.BASE / "runtime" / unit).is_file())

    def test_native_templates(self):
        spec, arch = m.render("rpm"), m.render("arch")
        self.assertIn(f"Packager: {m.CONTACT}\n", spec)
        self.assertIn(f"{m.CONTACT} - {m.VERSION}-1\n", spec)
        self.assertNotRegex(spec, "@[A-Z_]+@")
        self.assertNotRegex(arch, "@(CORE|WEB)_(HOMEPAGE|SUMMARY|LICENSE)@")
        for name, info in m.PACKAGES.items():
            self.assertIn(f"Summary: {info['summary']}\n", spec)
            self.assertIn(f"URL: {info['homepage']}\n", spec)
            self.assertIn(f"License: {info['license']}\n", spec)
            self.assertIn(info["summary"], arch)
            self.assertIn(info["homepage"], arch)
            self.assertIn(info["license"], arch)
            self.assertIn(len(info["paragraphs"]), (2, 3))
            self.assertLessEqual(len(info["summary"]), 70)
            for paragraph in info["paragraphs"]:
                self.assertIn(paragraph, " ".join(spec.split()))

    def test_install(self):
        for kind in ("deb", "rpm", "arch", "nix"):
            prefix = self.root / kind / "usr"
            share = prefix / "share"
            for name, info in m.PACKAGES.items():
                with self.subTest(kind=kind, name=name):
                    doc = share / "doc" / name
                    m.write(doc / "LICENSE", "license")
                    if name == m.WEB:
                        m.write(doc / "licenses/test.txt", "notices")
                    m.main("stage", kind, name, str(prefix))
                    self.assertIn("Console RDP", (doc / "README.md").read_text())
                    changelog = (doc / "CHANGELOG.md").read_text()
                    self.assertIn(f"# Console RDP {m.VERSION}\n", changelog)
                    self.assertEqual("# Console RDP 0.1.0\n" in changelog, name == m.CORE)
                    self.assertEqual(json.loads((doc / "update.json").read_text()), m.update())
                    if kind in ("rpm", "arch"):
                        licenses = share / "licenses" / name
                        self.assertEqual((licenses / "LICENSE").read_text(), "license")
                        if name == m.WEB:
                            self.assertEqual((licenses / "licenses/test.txt").read_text(), "notices")
                    if name == m.CORE:
                        self.assertEqual((prefix / "lib/console-rdp/VERSION").read_text().strip(), m.VERSION)
                    zsh = "vendor-completions" if kind == "deb" else "site-functions"
                    for cmd in info["commands"]:
                        for path in (
                            f"bash-completion/completions/{cmd}",
                            f"zsh/{zsh}/_{cmd}",
                            f"fish/vendor_completions.d/{cmd}.fish",
                        ):
                            self.assertTrue((share / path).read_bytes())
                    for man in (share / "man").glob("man?/*"):
                        data = man.read_bytes()
                        if kind == "deb":
                            data = gzip.decompress(data)
                        self.assertEqual(data, (m.DOCS / "man" / man.name.removesuffix(".gz")).read_bytes())
            self.assertEqual(len(list((share / "man").glob("man?/*"))), 5)

    def test_appstream(self):
        for name, info in m.PACKAGES.items():
            m.stage("nix", name, self.root)
            path = self.root / "share/metainfo" / (info["id"] + ".metainfo.xml")
            xml = ET.parse(path)
            self.assertEqual(xml.findtext("id"), info["id"])
            self.assertEqual(xml.findtext("summary"), info["summary"])
            self.assertEqual(xml.findtext("project_license"), info["license"])
            self.assertEqual(xml.findtext("url[@type='homepage']"), info["homepage"])
            self.assertEqual(xml.findtext("update_contact"), m.CATALOG["maintainer"]["email"])
            self.assertEqual([e.text for e in xml.findall("description/p")], info["paragraphs"])
            self.assertEqual([e.text for e in xml.findall("provides/binary")], info["commands"])
            self.assertEqual(xml.find("releases/release").get("version"), m.VERSION)
            if shutil.which("appstreamcli"):
                subprocess.run(["appstreamcli", "validate", "--no-net", path], check=True)

    @unittest.skipUnless(shutil.which("dpkg-deb"), "requires dpkg-deb")
    def test_debian(self):
        version = f"{m.VERSION}-1.noble"
        for name, info in m.PACKAGES.items():
            stage = self.root / name
            m.stage("deb", name, stage / "usr")
            deps = "python3" if name == m.CORE else f"console-rdp (= {version})"
            m.main("deb", name, str(stage), "noble", "amd64", deps)
            deb = self.root / f"{name}.deb"
            output("dpkg-deb", "--build", "--root-owner-group", stage, deb)
            for field, value in (
                ("Version", version),
                ("Depends", deps),
                ("Homepage", info["homepage"]),
                ("Maintainer", m.CONTACT),
                ("X-License", info["license"]),
                ("X-Release-Notes", m.RELEASE),
            ):
                self.assertEqual(output("dpkg-deb", "-f", deb, field), value)
            desc = output("dpkg-deb", "-f", deb, "Description")
            summary, paragraphs = desc.split("\n", 1)
            self.assertEqual(summary, info["summary"])
            self.assertEqual([" ".join(p.split()) for p in paragraphs.split("\n .\n")], info["paragraphs"])
            output("md5sum", "--check", "--quiet", "DEBIAN/md5sums", cwd=stage)
            log = stage / "usr/share/doc" / name / "changelog.gz"
            content = gzip.decompress(log.read_bytes()).decode()
            self.assertEqual(content.strip(), "".join(m.deb_changelog("noble", m.VERSION)).strip())
            if shutil.which("dpkg-parsechangelog"):
                self.assertEqual(output("dpkg-parsechangelog", "-l-", "-SVersion", input=content), version)

    def test_version_without_setup(self):
        script = m.BASE / "runtime/console-rdp-setup.py"
        self.assertEqual(output(sys.executable, "-IB", script, "--version", cwd=self.root), m.VERSION)
        self.assertEqual(output("bash", m.ROOT / "setup.sh", "--version", cwd=self.root), m.VERSION)
        self.assertEqual(list(self.root.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
