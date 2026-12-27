#!/usr/bin/python3 -B
# SPDX-License-Identifier: Apache-2.0
"""No real compositor, authenticated portal, or graphical desktop is required."""
import argparse
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import desktop


class Layout(unittest.TestCase):
    small = [0, 32, 1280, 768]
    large = [1280, 0, 2752, 1976]

    def test_edges_and_scale(self):
        self.assertEqual(desktop.scale(self.small, self.small, self.large), self.large)
        a = desktop.scale([0, 32, 639, 768], self.small, self.large)
        b = desktop.scale([639, 32, 641, 768], self.small, self.large)
        self.assertEqual(a[0] + a[2], b[0])
        self.assertEqual(desktop.scale([-30, 1200, 1700, 768], self.small, self.large), self.large)
        with self.assertRaises(desktop.Failure):
            desktop.scale(self.small, [0, 0, 0, 0], self.large)

    def test_roundtrip(self):
        one = {"id": "a", "output": "DP-1", "rect": [13, 51, 719, 602], "desk": 2}
        two = dict(one, id="closed")
        original = dict(area=self.small, focus="a", windows=[one, two])
        state = dict(original=original, source="DP-1", virtual="Meta-0")
        current = dict(area=self.large, remote=self.large, windows=[one])
        outbound = desktop.placements(state, current, False)
        self.assertEqual(len(outbound["windows"]), 1)
        self.assertEqual(outbound["target"], "Meta-0")
        self.assertEqual(outbound["windows"][0]["rect"], [1308, 49, 1546, 1549])
        current["windows"] = [dict(one, rect=self.large, output="Meta-0"), dict(one, output="HDMI-A-0", id="side"),
                              dict(one, id="new", output="Meta-0", rect=self.large)]
        restored = desktop.placements(state, current, True)
        self.assertEqual(restored["windows"], [one, dict(one, id="new", output="Meta-0", rect=self.small)])
        self.assertEqual(restored["focus"], "a")

    def test_unsafe_names(self):
        for name in ("auto", "", "../", '-x', 'DP-1\n', 'DP-1";return'):
            with self.assertRaises(desktop.Failure):
                desktop.check_output(name)


class PlasmaLayout(unittest.TestCase):
    def setUp(self):
        self.adapter = desktop.Shell.__new__(desktop.Shell)
        self.adapter.kde = True
        self.adapter.exchange = Mock()
        self.adapter.read = Mock()
        self.state = dict(source="DP-1", virtual="virtual", original=dict(
            area=[0, 0, 1200, 860], focus="terminal", shell={"desktop": True, "panels": 1},
            windows=[dict(id="terminal", rect=[0, 0, 600, 860])]))
        self.moving = dict(area=[1200, 0, 800, 600],
                           shell={"desktop": True, "panels": 0},
                           windows=[dict(id="terminal", output="DP-1")])
        self.ready = dict(self.moving, area=[1200, 0, 800, 560],
                          shell={"desktop": True, "panels": 1},
                          windows=[dict(id="terminal", output="virtual")])

    @patch.object(desktop.time, "sleep")
    def test_wait_for_panel_before_scaling(self, sleep):
        self.adapter.read.side_effect = [self.moving, self.ready, self.ready]
        self.adapter.place(self.state, False)
        command = self.adapter.exchange.call_args.args[0]
        self.assertEqual(command["windows"][0]["rect"], [1200, 0, 400, 560])
        self.assertEqual(self.adapter.read.call_count, 3)

    @patch.object(desktop.time, "monotonic", side_effect=[0, 2])
    def test_partial_shell_move_aborts_before_placing_apps(self, clock):
        self.adapter.read.return_value = self.moving
        with self.assertRaisesRegex(desktop.Failure, "Plasma"):
            self.adapter.place(self.state, False)
        self.adapter.exchange.assert_not_called()

    @patch.object(desktop.time, "sleep")
    @patch.object(desktop.time, "monotonic", side_effect=[0, 2])
    def test_restore_apps_even_if_panel_stays_behind(self, clock, sleep):
        self.adapter.read.return_value = self.moving
        self.adapter.place(self.state, True)
        command = self.adapter.exchange.call_args.args[0]
        self.assertEqual(command["target"], "DP-1")
        self.assertEqual(command["windows"][0]["rect"], [0, 0, 600, 860])

    @patch.object(desktop.time, "sleep")
    def test_gnome_uses_existing_work_area_without_shell_metadata(self, sleep):
        self.adapter.kde = False
        self.adapter.read.return_value = {k: v for k, v in self.ready.items() if k != "shell"}
        self.adapter.place(self.state, False)
        self.assertEqual(self.adapter.read.call_count, 2)
        self.assertEqual(self.adapter.exchange.call_args.args[0]["target"], "virtual")


class Isolated(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.approval = self.root / "approval"
        self.journal = self.root / "layout.json"
        self.shell = Mock(identity=["owner", 77])
        self.shell.read.return_value = {"windows": [], "focus": "", "area": [0, 32, 1280, 768]}
        self.start(patch.object(desktop, "Shell", return_value=self.shell))
        self.start(patch.object(desktop, "APPROVAL", self.approval))
        self.start(patch.dict(os.environ, XDG_CURRENT_DESKTOP="KDE", XDG_DATA_HOME=tmp.name))
        self.consent = self.start(patch.object(desktop, "consent"))

    def start(self, context):
        self.addCleanup(context.stop)
        return context.start()

    def action(self, name, *values, source="DP-1"):
        args = argparse.Namespace(operation=name, connector=source, values=values)
        desktop.run(args, self.root, self.root)

    def test_requires_approval_and_identical_session(self):
        self.action("recover")
        with self.assertRaises(desktop.Failure):
            self.action("snapshot")
        self.action("approve")
        self.action("approve")
        self.consent.assert_called_once()
        with self.assertRaises(desktop.Failure):
            self.action("snapshot", source="DP-2")
        self.action("snapshot")
        self.assertEqual(self.journal.stat().st_mode & 0o777, 0o600)
        with self.assertRaises(desktop.Failure):
            self.action("snapshot")
        with self.assertRaises(desktop.Failure):
            self.action("apply", "DP-1", 2752, 1976)
        with self.assertRaises(desktop.Failure):
            self.action("apply", "Meta-0", 8192, 8192)
        self.action("apply", "Meta-0", 2752, 1976)
        with self.assertRaises(desktop.Failure):
            self.action("apply", "Meta-1", 1976, 2752)
        self.action("apply", "Meta-0", 1976, 2752)
        self.shell.identity = ["owner", 78]
        with self.assertRaises(desktop.Failure):
            self.action("recover")
        self.assertTrue(self.journal.exists())
        self.shell.identity = ["owner", 77]
        self.action("recover")
        self.assertFalse(self.journal.exists())
        self.action("disable")
        self.assertFalse(self.approval.exists())

    def test_temporary_approval_keeps_gnome_unchanged(self):
        os.environ["XDG_CURRENT_DESKTOP"] = "GNOME"
        args = argparse.Namespace(operation="approve", connector="DP-1", values=[])
        self.shell.call.return_value = {}
        with self.assertRaises(desktop.Failure):
            desktop.run(args, self.root, self.root, temporary=True)
        self.consent.assert_not_called()
        self.shell.call.return_value = {"state": 1}
        desktop.run(args, self.root, self.root, temporary=True)
        self.consent.assert_called_once_with("GNOME", "DP-1", True)
        self.assertTrue((self.root / "dynamic.approval").is_file())
        self.assertFalse(self.approval.exists())
        self.assertFalse(desktop.app_data().exists())
        self.shell.extension.assert_not_called()
        args.operation = "snapshot"
        desktop.run(args, self.root, self.root, temporary=True)
        self.assertTrue(self.journal.exists())
        args.operation = "recover"
        desktop.run(args, self.root, self.root, temporary=True)
        self.assertFalse(self.journal.exists())

    def test_live_rotation_preserves_edits_and_new_windows(self):
        area = [0, 0, 1280, 800]
        original = dict(id="old", output="DP-1", rect=[100, 100, 400, 350])
        before = dict(area=area, focus="old", windows=[original])
        self.shell.read.return_value = before
        self.action("approve")
        self.action("snapshot")
        with self.assertRaises(desktop.Failure):
            self.action("resize", 800, 1280)
        self.action("apply", "Meta-0", 1280, 800)
        changed = dict(original, output="Meta-0", rect=[1600, 200, 640, 400])
        new = dict(changed, id="new", rect=[1280, 0, 320, 200])
        side = dict(new, id="side", output="DP-2")
        self.shell.read.return_value = dict(remote=[1280, 0, 1280, 800], focus="new",
                                            shell={"desktop": True, "panels": 2},
                                            windows=[changed, new, side])
        self.action("resize", 800, 1280)
        saved = json.loads(self.journal.read_text())
        self.assertEqual(saved["original"], before)
        self.assertEqual(saved["live"]["windows"], [changed, new])
        self.assertEqual(saved["live"]["shell"], {"desktop": True, "panels": 2})
        portrait = [1280, 0, 800, 1280]
        current = dict(remote=portrait, area=portrait, windows=[new, changed, side])
        placed = desktop.placements(saved, current, False)
        self.assertEqual(placed["focus"], "new")
        self.assertEqual(placed["windows"], [
            dict(changed, rect=[1480, 320, 400, 640]), dict(new, rect=[1280, 0, 200, 320])])
        current["windows"] = placed["windows"]
        restored = desktop.placements(saved, current, True)
        self.assertEqual(restored["focus"], "old")
        self.assertEqual(restored["windows"], [original, dict(new, rect=[0, 0, 320, 200])])

    def test_preserve_journal_on_error(self):
        self.action("approve")
        self.action("snapshot")
        self.shell.place.side_effect = desktop.Failure("failed")
        with self.assertRaises(desktop.Failure):
            self.action("apply", "Meta-0", 2752, 1976)
        self.assertTrue(json.loads(self.journal.read_text())["moving"])
        with self.assertRaises(desktop.Failure):
            self.action("restore")
        self.assertTrue(self.journal.exists())
        self.shell.place.side_effect = None
        self.action("recover")
        self.assertFalse(self.journal.exists())

    def test_declined_and_unmanaged_extension(self):
        self.consent.side_effect = desktop.Failure("no")
        with self.assertRaises(desktop.Failure):
            self.action("approve")
        self.assertFalse(self.approval.exists())
        folder = desktop.app_data()
        folder.mkdir(mode=0o700, parents=True)
        external = folder / "extension.js"
        external.write_text("existing")
        with self.assertRaises(desktop.Failure):
            desktop.install_extension()
        self.assertEqual(external.read_text(), "existing")

    def test_symlink_rejected(self):
        self.approval.symlink_to(self.root / "anything")
        with self.assertRaises(desktop.Failure):
            self.action("approve")


if __name__ == "__main__":
    unittest.main()
