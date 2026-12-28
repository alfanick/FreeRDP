#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the hand-edited manuals against shipped CLI help, configuration and guides."""

import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SETUP = ROOT / "packaging/console-rdp/runtime/console-rdp-setup.py"
TOOLS = ROOT / "server/shadow/tools"
RELAY = ROOT / "client/Web/relay"
PAGES = ["console-rdp.1", "console-rdp-web.1", "rdpctl.1", "rdp-location.1", "console-rdp.conf.5"]


def source(name):
    return (HERE / name).read_text().replace(r"\-", "-")


def help_text(script, *args):
    # Only parser help. Do not perform setup, request a location or change live settings.
    return subprocess.check_output(
        [sys.executable, "-IB", str(script), *args, "--help"],
        env=dict(os.environ, LC_ALL="C", COLUMNS="200"),
        text=True,
    )


class Manuals(unittest.TestCase):
    def test_sections(self):
        for name in PAGES:
            with self.subTest(name=name):
                doc = source(name)
                cmd, section = name.rsplit(".", 1)
                self.assertIn(f".TH {cmd.upper()} {section} ", doc)
                self.assertIn(f".SH NAME\n{cmd} - ", doc)
                for heading in ["SYNOPSIS", "DESCRIPTION", "EXAMPLES", "SEE ALSO"]:
                    self.assertIn(f".SH {heading}\n", doc)
                self.assertIn("Amadeus Juskowiak <juskowiak@amadeusz.me>", doc)
                self.assertIn("https://alfanick.github.io/FreeRDP/", doc)
                self.assertEqual(doc.count(".EX\n"), doc.count(".EE\n"))

    def test_python_commands(self):
        for cmd, path in [
            ("console-rdp", SETUP),
            ("rdpctl", TOOLS / "rdpctl"),
            ("rdp-location", TOOLS / "rdp-location"),
        ]:
            with self.subTest(command=cmd):
                page = source(cmd + ".1")
                synopsis = page.split(".SH SYNOPSIS\n")[1].split(".SH DESCRIPTION")[0]
                help_output = help_text(path)
                if cmd == "rdpctl":
                    for action in re.search(r"\{([^}]+)\}", help_output)[1].split(","):
                        help_output += help_text(path, action)
                for option in set(re.findall(r"--[a-z][\w-]*", help_output)):
                    self.assertIn(option, page)
                for choices in re.findall(r"\{([a-z,]+)\}", help_output):
                    for value in choices.split(","):
                        self.assertRegex(synopsis, rf"\b{value}\b")

    def test_packaged_web_flags(self):
        # Exclude the --local and build-only flags of the source-tree test launcher.
        go = (RELAY / "main.go").read_text().split("func parseOptions()", 1)[1]
        go = go.split("\n\t} else {", 1)[0]
        flags = set(re.findall(r'flag\.\w+\((?:&[\w.]+, )?"([\w-]+)"', go))
        doc = source("console-rdp-web.1")
        self.assertIn("connector", flags)
        self.assertEqual(flags | {"help"}, set(re.findall(r"--([a-z][\w-]*)", doc)))
        modes = (RELAY / "main.go").read_text().split("switch o.mode {", 1)[1].split(":", 1)[0]
        for mode in re.findall(r'"([\w-]+)"', modes):
            self.assertIn(f"\n.B {mode}\n", doc.split(".SH CONNECTION MODES\n")[1])

    def test_settings(self):
        setup = runpy.run_path(str(SETUP))
        page = source("console-rdp.conf.5")
        keys = set(setup["DESKTOP"]) | set(setup["PERFORMANCE"]) | {"ASPECT", "INPUT", "LOCATION"}
        expected = {setup["FEATURE"] + key for key in keys}
        self.assertEqual(set(re.findall(r"^\.B (FREERDP_SHADOW_\w+)$", page, re.M)), expected)
        for name in setup["DISPLAY_DEFAULTS"]:
            self.assertIn(f"\n.B {name}\n", page)

    def test_documented_examples(self):
        examples = "\n".join(
            block for name in PAGES for block in re.findall(r"(?ms)^\.EX\n(.*?)^\.EE$", source(name))
        ).splitlines()
        # These commands are shared with the guides. Compare without executing them.
        for guide, commands in {
            "README.md": ["console-rdp setup", "rdpctl watch", "rdpctl bandwidth 250000"],
            "docs/console-rdp/install.md": ["console-rdp doctor", "FREERDP_SHADOW_KBPS=250000"],
            "docs/console-rdp/adaptive-graphics.md": ["rdpctl predictive auto", "rdpctl quality auto"],
            "docs/console-rdp/dynamic.md": ["rdpctl dynamic yes", "rdpctl dynamic status --json"],
            "telemetry/observability.md": ["rdpctl telemetry on 127.0.0.1:9339", "rdpctl telemetry status --json"],
            "client/Web/README.md": [
                "console-rdp-web --check && console-rdp-web",
                "console-rdp-web --fixed --monitor 0",
                "console-rdp-web --connector DP-1",
                "console-rdp-web --mode udp --log-level debug",
            ],
        }.items():
            content = (ROOT / guide).read_text()
            for cmd in commands:
                with self.subTest(guide=guide, command=cmd):
                    self.assertIn(cmd, content)
                    self.assertIn(cmd, examples)
        self.assertIn("rdp-location --check", examples)

    @unittest.skipUnless(shutil.which("groff"), "groff unavailable")
    def test_render(self):
        for name in PAGES:
            with self.subTest(name=name):
                rendered = subprocess.run(
                    ["groff", "-ww", "-Tutf8", "-man", str(HERE / name)],
                    check=True, text=True, capture_output=True,
                )
                self.assertFalse(rendered.stderr)
                self.assertIn("SYNOPSIS", rendered.stdout)


if __name__ == "__main__":
    unittest.main()
