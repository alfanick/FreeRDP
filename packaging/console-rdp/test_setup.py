#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Unit tests for Console RDP setup without a desktop, network or system changes."""

from contextlib import redirect_stdout, ExitStack
import errno
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch, Mock


def load(name):
    path = Path(__file__).parent / "runtime" / (name + ".py")
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


installer = load("console-rdp-setup")
geo = load("geoclue")
A = installer.Address
network = {"INTERFACE": "eth0", "ADDRESS": "auto4", "PORT": "3389", "MONITOR": "0"}


class SetupTests(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.stack.enter_context(redirect_stdout(io.StringIO()))
        self.config = Path(self.stack.enter_context(tempfile.TemporaryDirectory()))
        tls = self.config / "freerdp/shadow"
        tls.parent.mkdir(mode=0o700)
        tls.mkdir(mode=0o700)
        self.stack.enter_context(
            patch.multiple(
                installer,
                CONFIG=self.config,
                TLS=tls,
                KEY=tls / "shadow.key",
                CERT=tls / "shadow.crt",
                SAM=self.config / "SAM",
                DRIVES=self.config / "shortcut",
                GEO_UNIT=self.config / "service",
            )
        )
        self.ip = A("eth0", "192.0.2.1")

    def test_repositories(self):
        for system, release, code in [
            ("ubuntu", "24.04", "noble"),
            ("linuxmint", "22.3", "noble"),
            ("debian", "13", "trixie"),
            ("ubuntu", "26.04", "resolute"),
            ("linuxmint", "27", "resolute"),
            ("fedora", "44", "44"),
            ("fedora", "45", "45"),
        ]:
            for arch in ("x86_64", "aarch64"):
                repo = installer.repository({"ID": system, "VERSION_ID": release}, arch)
                self.assertEqual(repo.release, code)
                self.assertIn(str(repo.key), repo.content())
                self.assertIn(installer.BASE, repo.content())
                if repo.manager == "apt":
                    self.assertIn("Signed-By:", repo.content())
                else:
                    self.assertIn("repo_gpgcheck=1", repo.content())
                    self.assertIn("gpgcheck=1", repo.content())
        for osinfo in [
            {"ID": "linuxmint", "VERSION_ID": "27", "UBUNTU_CODENAME": "noble"},
            {"ID": "debian", "VERSION_ID": "12"},
            {"ID": "fedora", "VERSION_ID": "43"},
        ]:
            self.assertIsNone(installer.repository(osinfo, "x86_64"))

    def test_apt_does_not_remove_packages_and_rolls_back_own_files(self):
        repo = installer.repository({"ID": "debian", "VERSION_ID": "13"}, "aarch64")

        def execute(*args):
            if "--no-remove" in args:
                raise subprocess.CalledProcessError(100, args)

        with (
            patch.object(installer, "execute", side_effect=execute) as calls,
            patch.object(installer, "repo_files", return_value=(False, True)),
            patch.object(installer, "confirm", return_value=True),
        ):
            with self.assertRaises(subprocess.CalledProcessError):
                installer.update_packages(repo)
        calls.assert_any_call("sudo", "apt-get", "--no-remove", "install", "console-rdp")
        calls.assert_called_with("sudo", "rm", "-f", "--", repo.file)

    def test_refuses_another_signing_key(self):
        output = "pub:::::::::\nfpr:::::::::" + installer.FINGERPRINT + ":\n"
        with patch.object(installer, "run", return_value=Mock(returncode=0, stdout=output)):
            installer.verified_key(None, None)
        for bad in ["", output + output, output.replace(installer.FINGERPRINT, "00" * 20)]:
            with patch.object(installer, "run", return_value=Mock(returncode=0, stdout=bad)):
                with self.assertRaises(installer.SetupError):
                    installer.verified_key(None, None)

    def test_network_order_and_filtering(self):
        items = [
            {},
            {
                "ifname": "eth0",
                "addr_info": [
                    {"family": "inet", "local": self.ip.ip},
                    {"family": "inet6", "local": "fe80::1234"},
                    {"family": "inet", "local": "0.0.0.0"},
                ],
            },
            {"ifname": "tailscale0", "addr_info": [{"family": "inet", "local": "100.64.2.4"}]},
        ]
        with patch.object(installer, "run", return_value=Mock(returncode=0, stdout=json.dumps(items))):
            self.assertEqual(installer.addresses(), [A("tailscale0", "100.64.2.4"), self.ip])
        self.assertEqual(A("eth0", "fd00::1").host, "[fd00::1]")

    def test_no_address_or_device_fallback(self):
        more = A("eth0", "192.0.2.2")
        self.assertEqual(installer.resolve(network, [more]), more)
        for choices in ([], [self.ip, more], [A("wlan1", self.ip.ip)]):
            with self.assertRaises(installer.SetupError):
                installer.resolve(network, choices)
        fixed = dict(network, ADDRESS=self.ip.ip)
        self.assertEqual(installer.resolve(fixed, [self.ip, more]), self.ip)
        with self.assertRaises(installer.SetupError):
            installer.resolve(fixed, [more])

    def test_address_following_stops_before_binding_a_public_ip(self):
        for iface in ("eth0", "tailscale0"):
            for value in ("8.8.8.8", "2001:4860:4860::8888"):
                public = A(iface, value)
                previous = dict(network, INTERFACE=iface, ADDRESS=f"auto{public.version}")
                with self.assertRaises(installer.SetupError):
                    installer.resolve(previous, [public])
                with patch("builtins.input", side_effect=["", "n"]):
                    with self.assertRaises(installer.SetupError):
                        installer.choose_network({}, [public])
                # Consent permits only the fixed address, with no follow prompt.
                with patch("builtins.input", side_effect=["", "y", ""]):
                    fixed = installer.choose_network({}, [public])
                self.assertEqual(fixed["ADDRESS"], value)
                self.assertEqual(installer.resolve(fixed, [public]), public)

    def test_tailscale_follows_cgnat_and_ula_addresses(self):
        for ip in ("100.64.1.17", "fd7a:115c:a1e0::1"):
            vpn = A("tailscale0", ip)
            with patch("builtins.input", return_value=""):
                preferred = installer.choose_network({}, [vpn, self.ip])
            self.assertEqual(preferred["ADDRESS"], f"auto{vpn.version}")
            self.assertEqual(installer.resolve(preferred, [vpn, self.ip]), vpn)

    def test_fedora_remove_keeps_unrelated_dependencies(self):
        repo = installer.repository({"ID": "fedora", "VERSION_ID": "44"}, "x86_64")
        with (
            patch.object(installer, "execute") as calls,
            patch.object(installer, "repo_files", return_value=(False, False)),
            patch.object(installer, "SHADOW", self.config / "not-installed"),
        ):
            installer.remove_package(repo)
        calls.assert_called_once_with("sudo", "dnf", "remove", "--no-autoremove", "console-rdp")

    def test_rear_camera_selector(self):
        share = dict(installer.IPAD, CAMERA_DEVICE="rear", LOCATION="0", INPUT="", ASPECT="")
        installer.save_config("network.conf", network)
        installer.save_config("sharing.conf", share, installer.FEATURE)
        installer.save_config("performance.conf", installer.PERFORMANCE, installer.FEATURE)
        self.assertEqual(installer.configuration()[1]["CAMERA_DEVICE"], "rear")
        share["CAMERA_DEVICE"] = "back"
        installer.save_config("sharing.conf", share, installer.FEATURE)
        with self.assertRaises(installer.SetupError):
            installer.configuration()

    def test_private_settings(self):
        with patch("builtins.input", side_effect=["2", "", "", "", "", ""]):
            share, perf, location = installer.choose_features({}, {})
        self.assertEqual(share["DRIVES"], "rw")
        self.assertEqual(share["INPUT"], "2752x1976")
        self.assertFalse(location)
        self.assertEqual(share["LOCATION"], "0")
        installer.save_config("network.conf", network)
        installer.save_config("sharing.conf", share, installer.FEATURE)
        installer.save_config("performance.conf", perf, installer.FEATURE)
        self.assertEqual(installer.configuration(), (network, share, perf))
        with (self.config / "network.conf").open("a") as f:
            f.write("LD_PRELOAD=/untrusted.so\n")
        with self.assertRaises(installer.SetupError):
            installer.configuration()

    def test_desktop_has_no_redirection_by_default(self):
        with patch("builtins.input", side_effect=["", "", "", "n", "n", ""]):
            share, perf, location = installer.choose_features({}, {})
        for key in ("AUDIO", "MICROPHONE", "CAMERA", "CLIPBOARD", "DRIVES", "TOUCH", "LOCATION"):
            self.assertEqual(share[key], "0")
        self.assertEqual(perf["HWACCEL"], "0")
        self.assertEqual(perf["UDP"], "0")
        self.assertEqual(perf["EXPERIMENTAL_CODEC"], "off")
        self.assertFalse(location)

    def test_legacy_performance_and_optional_codec(self):
        sharing = dict(installer.DESKTOP, LOCATION="0", INPUT="", ASPECT="")
        installer.save_config("network.conf", network)
        installer.save_config("sharing.conf", sharing, installer.FEATURE)
        legacy = installer.PERFORMANCE.copy()
        del legacy["EXPERIMENTAL_CODEC"]
        installer.save_config("performance.conf", legacy, installer.FEATURE)
        path = self.config / "performance.conf"
        before = path.read_bytes()
        self.assertEqual(installer.configuration()[2]["EXPERIMENTAL_CODEC"], "off")
        self.assertEqual(path.read_bytes(), before)
        for index, codec in enumerate(("off", "auto", "hevc", "av1"), start=1):
            with patch("builtins.input", side_effect=["", "", "", "", "", str(index)]):
                _, perf, _ = installer.choose_features({}, legacy)
            self.assertEqual(perf["EXPERIMENTAL_CODEC"], codec)
            installer.save_config("performance.conf", perf, installer.FEATURE)
            self.assertEqual(installer.configuration()[2], perf)
        for bad in ("av2", "", "0", "hevc\nFREERDP_SHADOW_EXPERIMENTAL_CODEC=av1"):
            perf = dict(legacy, EXPERIMENTAL_CODEC=bad)
            installer.save_config("performance.conf", perf, installer.FEATURE)
            with self.assertRaises(installer.SetupError):
                installer.configuration()
        del legacy["UDP"]
        installer.save_config("performance.conf", legacy, installer.FEATURE)
        with self.assertRaises(installer.SetupError):
            installer.configuration()

    def test_repeated_setup_preserves_configuration(self):
        existing = dict(installer.IPAD, LOCATION="1", ASPECT="2048x1536", INPUT="2048x1536")
        tuning = dict(installer.PERFORMANCE, HWACCEL="0", UDP="0", KBPS="6000", EXPERIMENTAL_CODEC="hevc")
        with patch("builtins.input", return_value=""):
            share, perf, geo = installer.choose_features(existing, tuning)
        self.assertEqual(existing, share)
        self.assertEqual(tuning, perf)
        self.assertFalse(geo)

    def test_setup_skips_second_restart_only_for_unchanged_upgrade(self):
        share = dict(installer.DESKTOP, LOCATION="0", INPUT="", ASPECT="")
        installer.save_config("network.conf", network)
        installer.save_config("sharing.conf", share, installer.FEATURE)
        installer.save_config("performance.conf", installer.PERFORMANCE, installer.FEATURE)
        installer.write_private(installer.SAM, b"testuser:::" + b"1" * 32 + b":::\n")
        execute = Mock()
        options = Mock(return_value=(share, installer.PERFORMANCE, False))
        with patch.multiple(
            installer,
            x11_depth=Mock(return_value=30),
            property_value=lambda key: "fresh" if key == "InvocationID" else "",
            choose_network=lambda old, _: old,
            addresses=lambda: [self.ip],
            monitors=lambda: {"0": "primary"},
            menu=Mock(return_value=0),
            choose_features=options,
            confirm=Mock(return_value=True),
            certificate=Mock(return_value="verified"),
            desktop_fallback=Mock(),
            execute=execute,
            run=Mock(return_value=Mock(returncode=0)),
            listener=Mock(return_value=True),
            active_peer=Mock(return_value=False),
            import_display=Mock(),
        ), patch.dict(os.environ, CONSOLE_RDP_PACKAGE_RESTART="fresh"):
            installer.configure()
            self.assertFalse(any("restart" in call.args for call in execute.call_args_list))
            os.environ["CONSOLE_RDP_PACKAGE_RESTART"] = "fresh"
            options.return_value = (share, dict(installer.PERFORMANCE, UDP="0"), False)
            installer.configure()
            execute.assert_called_with("systemctl", "--user", "restart", installer.UNIT)

    def test_tls_reuse_and_partial_pair_refusal(self):
        old = os.umask(0o077)
        self.addCleanup(os.umask, old)
        fp = installer.certificate(self.ip)
        self.assertEqual(len(fp.split(":")), 32)
        self.assertEqual(fp, installer.certificate(self.ip))
        installer.KEY.unlink()
        with self.assertRaises(FileNotFoundError):
            installer.certificate(self.ip)
        self.assertFalse(installer.KEY.exists())

    def test_private_sam_no_link_or_replacement(self):
        credential = b"testuser:::" + b"1" * 32 + b":::\n"
        installer.write_private(installer.SAM, credential)
        self.assertEqual(installer.username(), "testuser")
        installer.SAM.chmod(0o644)
        with self.assertRaises(installer.SetupError):
            installer.username()
        installer.SAM.unlink()
        target = self.config / "unrelated"
        installer.SAM.symlink_to(target)
        with self.assertRaises(installer.SetupError):
            installer.write_private(installer.SAM, credential)
        self.assertFalse(target.exists())

    def test_shortcut_leaves_unrelated_files(self):
        installer.DRIVES.write_text("keep")
        installer.shortcut(True)
        installer.shortcut(False)
        self.assertEqual(installer.DRIVES.read_text(), "keep")
        installer.DRIVES.unlink()
        installer.shortcut(True)
        self.assertTrue(installer.DRIVES.is_symlink())
        installer.shortcut(False)
        self.assertFalse(installer.DRIVES.is_symlink())

    def test_drive_recovery_only_detaches_disconnected_console_mount(self):
        link = self.config / "rdp-drives"
        target = self.config / "rdp-drives-aBC123"
        link.symlink_to(target)
        target.mkdir(mode=0o700)
        entry = (
            f"91 25 0:91 / {target} rw - fuse rdp-drives rw,user_id={os.getuid()},group_id=0\n"
        ).encode()
        real_stat = Path.lstat

        def disconnected(path):
            if path == target:
                raise OSError(errno.ENOTCONN, "dead FUSE mount")
            return real_stat(path)

        with patch.object(installer, "run") as helper, patch.object(Path, "read_bytes") as mounts:
            mounts.return_value = entry
            installer.recover_drive_mount(str(self.config))  # Live target
            helper.assert_not_called()
            with patch.object(Path, "lstat", disconnected):
                for unrelated in [
                    b"",
                    entry + entry,
                    entry.replace(b"fuse ", b"ext4 "),
                    entry.replace(b"fuse rdp-drives", b"fuse other"),
                    entry.replace(b" / ", b" /subdir "),
                    entry.replace(b"user_id=", b"user_id=1"),
                ]:
                    mounts.return_value = unrelated
                    installer.recover_drive_mount(str(self.config))
                    helper.assert_not_called()
                mounts.return_value = entry
                helper.return_value.returncode = 0
                installer.recover_drive_mount(str(self.config))
                helper.assert_called_once_with("fusermount3", "-uz", target, timeout=3)
            self.assertEqual(link.readlink(), target)

    def test_drive_recovery_rejects_unrelated_links(self):
        link = self.config / "rdp-drives"
        with patch.object(Path, "read_bytes") as mounts, patch.object(installer, "run") as helper:
            for target in [
                self.config.parent / "rdp-drives-aBC123",
                self.config / "rdp-drives-x",
                Path("rdp-drives-aBC123"),
            ]:
                link.symlink_to(target)
                installer.recover_drive_mount(str(self.config))
                self.assertEqual(link.readlink(), target)
                link.unlink()
            mounts.assert_not_called()
            helper.assert_not_called()

    def test_listener_verifies_scope_and_process(self):
        for host, pid, ok in [
            (self.ip.ip + "%eth0", 74, True),
            (self.ip.ip + "%wlan1", 74, False),
            ("0.0.0.0", 74, False),
            (self.ip.ip + "%eth0", 740, False),
        ]:
            output = Mock(
                returncode=0,
                stdout=f'LISTEN 0 8 {host}:3389 0.0.0.0:* users:(("shadow",pid={pid},fd=9))',
            )
            with (
                patch.object(installer, "run", return_value=output),
                patch.object(installer, "service_pids", return_value=["74"]),
            ):
                self.assertEqual(installer.listener(self.ip, 3389), ok)

    def test_geo_service_restricted_to_one_user(self):
        fs = geo.files(4321, 123)
        self.assertIn(b"User=4321", fs[geo.SERVICE])
        self.assertIn(b"PrivateNetwork=yes", fs[geo.SERVICE])
        self.assertIn(b"SocketUser=geoclue", fs[geo.SOCKET])
        self.assertIn(b"SocketMode=0600", fs[geo.SOCKET])


if __name__ == "__main__":
    unittest.main()
