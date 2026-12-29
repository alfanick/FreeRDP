#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Unit tests for Console RDP setup without a desktop, network or system changes."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stderr, redirect_stdout, ExitStack
import errno
import importlib.util
import io
import json
import os
from pathlib import Path
import runpy
import socket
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
        self.stack.enter_context(patch.dict(os.environ, XDG_SESSION_TYPE="x11"))
        self.ip = A("eth0", "192.0.2.1")

    def test_dynamic_endpoint(self):
        ip6 = A("eth1", "fd00::1")
        addresses = [self.ip, ip6]
        endpoint = installer.dynamic_endpoint
        self.assertEqual(endpoint(network, addresses), (self.ip, 3390))
        self.assertEqual(endpoint(network, addresses, "[fd00::1]:4400"), (ip6, 4400))
        for bind in ("192.0.2.1:3389", "192.0.2.1:65536", "192.0.2.1:0",
                     "0.0.0.0:3390", "[::]:3390", "example.org:3390",
                     "192.0.2.2:3390", "fd00::1:3390"):
            with self.subTest(bind=bind), self.assertRaises((installer.SetupError, ValueError)):
                endpoint(network, addresses, bind)
        with self.assertRaises(installer.SetupError):
            endpoint(dict(network, PORT="65535"), addresses)
        with self.assertRaises(installer.SetupError):
            endpoint(network, addresses + [A("eth2", "fd00::1")], "[fd00::1]:4400")

    def test_dynamic_toggle(self):
        installer.save_config("network.conf", network)
        self.assertIsNone(installer.dynamic_saved(network))
        initial = dict(binding="", listening=False)
        binding = "192.0.2.1 3390 eth0"
        enabled = dict(binding=binding, listening=True, reason="none")
        with patch.object(installer, "addresses", return_value=[self.ip]), \
             patch.object(installer, "select_backend", return_value="x11"), \
             patch.object(installer, "dynamic_request",
                          side_effect=[initial, enabled, enabled, enabled, initial]) as request:
            self.assertEqual(installer.dynamic_manager("yes")["endpoint"], "192.0.2.1:3390")
            self.assertEqual(installer.dynamic_saved(network), binding)
            self.assertEqual((self.config / "dynamic.conf").stat().st_mode & 0o777, 0o600)
            self.assertTrue(installer.dynamic_manager("yes")["enabled"])
            self.assertFalse(installer.dynamic_manager("no")["enabled"])
            self.assertIsNone(installer.dynamic_saved(network))
            self.assertEqual([x.args[0] for x in request.call_args_list],
                             ["status", "yes " + binding, "status", "status", "no"])

    def test_dynamic_rollback(self):
        installer.save_config("network.conf", network)
        before = dict(binding="192.0.2.1 3390 eth0", listening=True)
        after = dict(binding="192.0.2.1 4444 eth0", listening=True)
        with patch.object(installer, "addresses", return_value=[self.ip]), \
             patch.object(installer, "select_backend", return_value="x11"), \
             patch.object(installer, "dynamic_request", side_effect=[before, after, before]) as request, \
             patch.object(installer, "save_config", side_effect=OSError("full")):
            with self.assertRaises(OSError):
                installer.dynamic_manager("yes", "192.0.2.1:4444")
            request.assert_called_with("yes " + before["binding"])
        self.assertIsNone(installer.dynamic_saved(network))

    def test_dynamic_offline(self):
        installer.save_config("dynamic.conf", {"BIND": "auto", "INTERFACE": "auto"})
        with patch.object(installer, "dynamic_request", side_effect=FileNotFoundError):
            status = installer.dynamic_manager("status")
            self.assertTrue(status["enabled"])
            self.assertFalse(status["listening"])
            with self.assertRaises(installer.SetupError):
                installer.dynamic_manager("yes")
            self.assertFalse(installer.dynamic_manager("no")["enabled"])

    def test_dynamic_ssh_status_without_desktop(self):
        runtime = self.config / "runtime"
        runtime.mkdir(mode=0o700)
        endpoint = runtime / "console-rdp-dynamic.sock"
        installer.save_config("dynamic.conf", {"BIND": "auto", "INTERFACE": "auto"})
        with (
            patch.dict(os.environ, {"SSH_CONNECTION": "192.0.2.2 2222 192.0.2.1 22"}, clear=True),
            patch.object(installer, "USER_RUNTIME", runtime),
            patch.object(installer, "adopt_desktop", side_effect=AssertionError("unexpected prompt")),
            patch.object(installer, "execute", side_effect=AssertionError("unexpected activation")),
            patch.object(os, "umask"),
            socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as server,
            ThreadPoolExecutor(max_workers=1) as pool,
            redirect_stdout(io.StringIO()) as output,
        ):
            server.bind(str(endpoint))
            endpoint.chmod(0o600)
            server.settimeout(3)

            def respond():
                request, address = server.recvfrom(128)
                server.sendto(b'{"binding":"192.0.2.1 3390 eth0","listening":true}', address)
                return request

            reply = pool.submit(respond)
            self.assertEqual(installer.dynamic_cli(["status", "--json"]), 0)
            self.assertEqual(reply.result(), b"status")
            self.assertEqual(json.loads(output.getvalue())["endpoint"], "192.0.2.1:3390")
            self.assertEqual(list(runtime.iterdir()), [endpoint])

    def test_dynamic_ssh_status_offline_and_unsafe_runtime(self):
        runtime = self.config / "runtime"
        with (
            patch.dict(os.environ, {"SSH_TTY": "/dev/pts/1", "DISPLAY": "localhost:10.0"}, clear=True),
            patch.object(installer, "USER_RUNTIME", runtime),
            patch.object(os, "umask"),
            redirect_stdout(io.StringIO()) as output,
            redirect_stderr(io.StringIO()) as error,
        ):
            self.assertEqual(installer.dynamic_cli(["status", "--json"]), 0)
            self.assertEqual(json.loads(output.getvalue())["reason"], "service_offline")
            self.assertFalse(runtime.exists())
            runtime.symlink_to(self.config)
            self.assertEqual(installer.dynamic_cli(["status"]), 1)
            self.assertIn("cannot be a symlink", error.getvalue())

    def wayland(self, desktop="KDE"):
        self.stack.enter_context(
            patch.dict(
                os.environ,
                XDG_SESSION_TYPE="wayland",
                XDG_CURRENT_DESKTOP=desktop,
                WAYLAND_DISPLAY="wayland-1",
                DISPLAY=":99",
                XDG_RUNTIME_DIR=str(self.config),
            )
        )
        for name in ("wayland-1", "pipewire-0"):
            sock = self.stack.enter_context(socket.socket(socket.AF_UNIX))
            sock.bind(str(self.config / name))

    def test_login_waits_for_wayland_display_import_before_backend_selection(self):
        self.wayland("ubuntu:GNOME")
        del os.environ["WAYLAND_DISPLAY"]
        del os.environ["XDG_CURRENT_DESKTOP"]
        before = os.environ.copy()
        current = {
            "WAYLAND_DISPLAY": "wayland-1",
            "XDG_CURRENT_DESKTOP": "ubuntu:GNOME",
            "PATH": "/do/not/import",
            "FREERDP_SHADOW_CLIPBOARD": "rich",
        }
        success = Mock(returncode=0, stdout=json.dumps(current))
        with (
            patch.object(installer, "run", side_effect=[Mock(returncode=1), success]),
            patch.object(installer.time, "sleep") as pause,
        ):
            installer.wait_for_desktop()
        self.assertEqual(pause.call_count, 2)
        self.assertEqual(installer.portal_display(), "GNOME")
        self.assertEqual(installer.shadow().parent.name, "portal")
        for key in ("PATH", "FREERDP_SHADOW_CLIPBOARD"):
            self.assertEqual(os.environ.get(key), before.get(key))

    def test_login_waits_for_named_socket_only(self):
        self.wayland()
        os.environ["WAYLAND_DISPLAY"] = "wayland-late"
        pending = self.stack.enter_context(socket.socket(socket.AF_UNIX))
        with (
            patch.object(installer, "run", return_value=Mock(returncode=0, stdout="{}")),
            patch.object(
                installer.time,
                "sleep",
                side_effect=lambda _: pending.bind(str(self.config / "wayland-late")),
            ) as pause,
        ):
            installer.wait_for_desktop()
        pause.assert_called_once()
        self.assertEqual(installer.portal_display(), "KDE Plasma")

    def test_login_does_not_fall_back_to_xwayland(self):
        self.wayland()
        del os.environ["WAYLAND_DISPLAY"]
        wrong = Mock(returncode=0, stdout='{"XDG_SESSION_TYPE":"x11","DISPLAY":":88"}')
        with (
            patch.object(installer, "run", return_value=wrong),
            patch.object(installer.time, "sleep"),
            patch.object(installer.time, "monotonic", side_effect=[0, 0.1, 1.1]),
        ):
            with self.assertRaisesRegex(installer.SetupError, "service will retry"):
                installer.wait_for_desktop(timeout=1)
        self.assertEqual(installer.shadow().parent.name, "portal")
        self.assertEqual(os.environ["DISPLAY"], ":99")

    def test_login_ready_x11_and_wayland_are_immediate(self):
        with (
            patch.object(installer, "run", side_effect=AssertionError("unexpected manager lookup")),
            patch.object(installer.time, "sleep", side_effect=AssertionError("unexpected sleep")),
        ):
            with patch.dict(os.environ, XDG_SESSION_TYPE="x11", WAYLAND_DISPLAY="stale"):
                installer.wait_for_desktop()
                self.assertEqual(installer.shadow().parent.name, "x11")
            self.wayland()
            installer.wait_for_desktop()

    def test_legacy_desktop_defaults_and_explicit_selection(self):
        self.assertEqual(installer.desktop_config(), installer.DISPLAY_DEFAULTS)
        self.assertEqual(installer.shadow().parent.name, "x11")
        self.assertNotIn("libei1", installer.backend_packages("apt"))
        self.assertIn("libxrandr2", installer.backend_packages("apt"))
        self.assertIn("libXrandr", installer.backend_packages("dnf"))
        self.wayland("ubuntu:GNOME")
        self.assertEqual(installer.select_backend(installer.desktop_config()), "portal")
        self.assertEqual(installer.shadow().parent.name, "portal")
        self.assertNotIn("libX11", installer.backend_packages("dnf"))
        self.assertNotIn("libXrandr", installer.backend_packages("dnf"))
        self.assertNotIn("libxrandr2", installer.backend_packages("apt"))
        self.assertEqual(installer.portal_display(), "GNOME")
        self.assertIsNone(installer.x11_depth())  # Xwayland DISPLAY must never be probed.
        with self.assertRaises(installer.SetupError):
            installer.select_backend({"BACKEND": "x11"})
        os.environ["XDG_CURRENT_DESKTOP"] = "Other"
        with self.assertRaises(installer.SetupError):
            installer.portal_display()
        for key, bad in (("PEN", "yes"), ("BACKEND", "mutter"), ("CONNECTOR", "DP-1\nPEN=1")):
            installer.save_config("desktop.conf", installer.DISPLAY_DEFAULTS | {key: bad})
            with self.assertRaises(installer.SetupError):
                installer.desktop_config()

    def test_wayland_setup_chooses_connector_without_opening_a_session(self):
        self.wayland()
        result = Mock(returncode=0, stdout="DP-2\t1920x1080\nHDMI-A-1\t3200x1800\n")
        with (
            patch.object(installer, "run", return_value=result) as probe,
            patch("builtins.input", return_value="2"),
        ):
            conf = installer.configure_portal(installer.DISPLAY_DEFAULTS, installer.IPAD)
        probe.assert_called_once_with(installer.shadow(), "/portal-monitors")
        self.assertEqual(conf["CONNECTOR"], "HDMI-A-1")
        self.assertEqual(conf["PEN"], "0")
        result.stdout = "DP-2\t1920x1080\nDP-2\t1920x1080\n"
        with (
            patch.object(installer, "run", return_value=result),
            self.assertRaises(installer.SetupError),
        ):
            installer.portal_monitors()

    def test_pen_only_on_separate_opt_in_with_uinput(self):
        self.wayland()
        with (
            patch.object(installer, "portal_monitors", return_value={"DP-1": "DP-1"}),
            patch("os.access", return_value=True),
            patch.object(installer, "confirm", return_value=True) as confirm,
        ):
            conf = installer.configure_portal(installer.DISPLAY_DEFAULTS, installer.IPAD)
            confirm.assert_called_once_with("Allow pen input via uinput?", False)
            self.assertEqual(
                installer.portal_environment(conf, installer.IPAD)[installer.FEATURE + "PEN"], "1"
            )
            self.assertNotIn(
                installer.FEATURE + "PEN", installer.portal_environment(conf, installer.DESKTOP)
            )
        with patch("os.access", return_value=False):
            self.assertNotIn(
                installer.FEATURE + "PEN", installer.portal_environment(conf, installer.IPAD)
            )

    def test_wayland_portal_launch_and_declined_exit(self):
        self.wayland()
        installer.save_config("desktop.conf", dict(installer.DISPLAY_DEFAULTS, CONNECTOR="DP-1"))
        installer.save_config("network.conf", network)
        installer.save_config(
            "sharing.conf", dict(installer.IPAD, INPUT="", ASPECT="", LOCATION="0"), installer.FEATURE
        )
        installer.save_config("performance.conf", installer.PERFORMANCE, installer.FEATURE)
        installer.write_private(installer.SAM, b"testuser:::" + b"1" * 32 + b":::\n")
        installer.write_private(self.config / "console-rdp-portal.status", b"state=ready\n")
        with (
            patch.object(installer, "fingerprint"),
            patch.object(installer, "addresses", return_value=[self.ip]),
            patch.object(installer, "recover_drive_mount"),
            patch.object(subprocess, "Popen") as launch,
            patch.dict(os.environ, FREERDP_SHADOW_PEN="1", FREERDP_SHADOW_PORTAL_TOKEN="stale"),
        ):
            launch.return_value.wait.return_value = 77
            self.assertEqual(installer.serve(), 77)
        args = launch.call_args.args[0]
        env = launch.call_args.kwargs["env"]
        self.assertIn("/subsystem:portal", args)
        self.assertFalse(any(a.startswith("/monitors") for a in args))
        self.assertEqual(env["FREERDP_SHADOW_PORTAL_MONITOR"], "DP-1")
        self.assertEqual(env["FREERDP_SHADOW_PORTAL_STATE"], str(self.config / "wayland"))
        installer.private(self.config / "wayland", True)
        self.assertNotIn("FREERDP_SHADOW_PORTAL_TOKEN", env)
        self.assertNotIn("FREERDP_SHADOW_PEN", env)
        self.assertFalse((self.config / "console-rdp-portal.status").exists())

    def test_portal_status_and_doctor_never_print_tokens(self):
        self.wayland()
        path = self.config / "console-rdp-portal.status"
        installer.write_private(path, b"state=locked\nmonitor=DP-1\nclipboard=0\nrestore_token=secret\n")
        self.assertEqual(installer.portal_status(), dict(state="locked", monitor="DP-1", clipboard="0"))
        records = {}
        with patch.object(installer, "portal_property", side_effect=[1, 4, 3, 1, 0]):
            installer.portal_diagnostics(
                lambda name, state, detail: records.update({name: (state, detail)})
            )
        self.assertEqual(records["RemoteDesktop"][0], "ok")
        self.assertIn("approval", records)
        self.assertEqual(records["touch"][0], "optional")
        self.assertNotIn("secret", repr(records))
        path.chmod(0o644)
        self.assertEqual(installer.portal_status(), {})

    def test_setup_waits_for_approval_not_just_the_port(self):
        self.wayland()
        with (
            patch.object(
                installer, "portal_status", side_effect=[{"state": "authorizing"}, {"state": "ready"}]
            ),
            patch.object(installer, "listener", return_value=True) as ready,
            patch("time.sleep") as pause,
        ):
            installer.wait_for_listener(self.ip, "3389")
            ready.assert_called_once()
            pause.assert_called_once()
        with (
            patch.object(installer, "portal_status", return_value={"state": "denied"}),
            patch.object(installer, "property_value", return_value="77"),
            self.assertRaisesRegex(installer.SetupError, "declined"),
        ):
            installer.wait_for_listener(self.ip, "3389")

    def test_wayland_pending_approval_or_lock_is_not_ready(self):
        self.wayland("ubuntu:GNOME")
        for state in ("locked", "authorizing"):
            with (
                patch.object(installer, "portal_status", return_value={"state": state}),
                patch.object(installer, "property_value", return_value="active"),
                patch.object(installer, "listener", return_value=True) as listener,
                patch("time.monotonic", side_effect=[5, 125]),
            ):
                self.assertFalse(installer.wait_for_listener(self.ip, "3389"))
                listener.assert_not_called()

    def test_reauthorize_only_changes_selected_desktop_after_stop(self):
        self.wayland("ubuntu:GNOME")
        folder = self.config / "wayland"
        folder.mkdir(mode=0o700)
        for desktop in ("kde", "gnome"):
            installer.write_private(folder / (desktop + ".token"), b"test-token")
        installer.save_config("desktop.conf", installer.DISPLAY_DEFAULTS)
        token = folder / "gnome.token"
        steps = []

        def execute(*args):
            self.assertEqual(args[:2], ("systemctl", "--user"))
            steps.append((args[2], token.is_file()))

        with patch.multiple(
            installer,
            active_peer=Mock(return_value=False),
            confirm=Mock(return_value=True),
            import_display=Mock(),
            execute=execute,
        ):
            installer.reauthorize()
        self.assertEqual(steps, [("stop", True), ("start", False)])
        self.assertTrue((folder / "kde.token").is_file())

    def test_dependency_alternatives_require_one_complete_backend(self):
        combine = runpy.run_path(str(Path(__file__).with_name("backend-deps.py")))["combine"]
        x11 = {"libc6", "libx11-6", "libxtst6"}
        portal = {"libc6", "libei1 (>= 1.1)", "libwayland-client0"}
        deps = combine(x11, portal, "deb").split(", ")
        self.assertIn("libc6", deps)
        self.assertNotIn("libc6", combine(x11, portal | {"libc6 (>= 2.40)"}, "deb").split(", "))
        self.assertEqual(len(deps), 5)
        for xi in x11 - portal:
            for pi in portal - x11:
                self.assertIn(f"{xi} | {pi}", deps)
        rpm = combine(x11, portal, "rpm")
        self.assertIn("((libx11-6 and libxtst6) or (libei1 (>= 1.1) and libwayland-client0))", rpm)
        with self.assertRaises(ValueError):
            combine(x11 | {"libei1 (>= 1.1)"}, portal, "deb")

    def test_rolling_repository_selection(self):
        with patch.object(installer, "OMA_BIN", self.config / "absent"):
            repo = installer.repository({"ID": "arch"}, "x86_64")
            self.assertEqual(repo.release, "arch")
            self.assertIsNone(installer.repository({"ID": "arch"}, "aarch64"))
            self.assertIsNone(installer.repository({"ID": "omarchy"}, "x86_64"))
        self.assertIn("SigLevel = Required TrustedOnly", repo.content())
        self.assertIn("/pacman/arch/$arch", repo.content())
        command = self.config / "omarchy-channel-current"
        command.touch()
        with patch.object(installer, "OMA_BIN", self.config), patch.object(subprocess, "run") as run:
            run.return_value = Mock(returncode=0, stdout="stable\n")
            repo = installer.repository({"ID": "arch"}, "x86_64")
            self.assertIn("/pacman/omarchy/$arch", repo.content())
            for channel in ("dev", "edge", "rc", ""):
                run.return_value.stdout = channel
                self.assertIsNone(installer.repository({"ID": "arch"}, "x86_64"))

    def test_raspberry_pi_requires_arm64_userspace(self):
        info = {"ID": "raspbian", "VERSION_ID": "13"}
        self.assertIsNone(installer.repository(info, "armv7l"))
        self.assertEqual(installer.repository(info, "aarch64").release, "trixie")
        with patch.object(installer, "run") as run:
            run.return_value = Mock(returncode=0, stdout="armhf\n")
            self.assertFalse(installer.apt_architecture_matches("aarch64"))
            run.return_value.stdout = "arm64\n"
            self.assertTrue(installer.apt_architecture_matches("aarch64"))

    def test_raspberry_pi_labwc_blocks_setup_before_install_and_reports_fallback(self):
        self.wayland("labwc:wlroots")
        issue = self.config / "rpi-issue"
        issue.touch()
        info = {"ID": "debian", "VERSION_ID": "13"}
        with (
            patch.object(installer, "RPI_ISSUE", issue),
            patch.object(installer, "LIB", self.config),
            patch.object(installer.platform, "freedesktop_os_release", return_value=info),
            patch.object(installer.platform, "machine", return_value="aarch64"),
            patch.object(installer, "run", return_value=Mock(returncode=0, stdout="arm64\n")),
            patch.object(installer, "addresses", return_value=[self.ip]),
            patch.object(installer, "portal_runtime", return_value=self.config),
            patch.object(installer, "portal_property") as probe,
            patch.object(installer, "update_packages") as update,
            patch.object(installer, "configure") as configure,
            patch.object(installer, "execute") as execute,
            patch.dict(os.environ, SSH_TTY="", SSH_CONNECTION=""),
            patch("os.getuid", return_value=1000),
            patch("os.umask"),
            patch.object(sys.stdin, "isatty", return_value=True),
        ):
            with (
                patch.object(sys, "argv", ["console-rdp", "doctor", "--json"]),
                redirect_stdout(io.StringIO()) as output,
            ):
                self.assertEqual(installer.main(), 1)
                result = json.loads(output.getvalue())
            self.assertFalse(result["ready"])
            self.assertNotIn("X11", result["checks"])
            wayland = result["checks"]["Wayland"]
            self.assertEqual(wayland["status"], "blocked")
            for phrase in ("labwc", "screen locks", "sudo raspi-config", "X11 (Openbox)", "raspberry-pi.md"):
                self.assertIn(phrase, wayland["detail"])
            os.environ["XDG_CURRENT_DESKTOP"] = "rpd-labwc"
            with (
                patch.object(sys, "argv", ["console-rdp", "setup"]),
                redirect_stdout(io.StringIO()) as output,
                redirect_stderr(io.StringIO()) as errors,
            ):
                self.assertEqual(installer.main(), 1)
                self.assertIn("[blocked] Wayland   " + wayland["detail"], output.getvalue())
                self.assertIn("before installing", errors.getvalue())
            probe.assert_not_called()
            update.assert_not_called()
            configure.assert_not_called()
            execute.assert_not_called()
            issue.unlink()
            with self.assertRaisesRegex(installer.SetupError, "Wayland control supports"):
                installer.portal_display()

    def test_nix_profile_and_module(self):
        root = Path(__file__).resolve().parents[2]
        self.assertIn(
            (root / "packaging/console-rdp/nix-bootstrap").read_text(), (root / "setup.sh").read_text()
        )
        info = {"ID": "nixos", "VERSION_ID": "26.11"}
        self.assertIsNone(installer.repository(info, "aarch64"))
        with patch.multiple(
            installer,
            NIX_PACKAGE=True,
            NIX_PROFILE=self.config / "profile",
            NIX_MODULE=self.config / "module",
            HOME=self.config,
        ):
            self.assertEqual(installer.repository(info, "aarch64").manager, "nix")
            self.assertEqual(installer.stable_command(), str(self.config / "profile/bin/console-rdp"))
            with self.assertRaises(installer.SetupError):
                installer.profile_links(True)
            self.assertFalse((self.config / ".config/systemd/user").exists())
            installer.NIX_MODULE.touch()
            self.assertEqual(installer.stable_command(), "/run/current-system/sw/bin/console-rdp")
            self.assertIsNone(installer.repository(dict(info, VERSION_ID="26.05"), "x86_64"))

    def test_nix_telemetry_unit_is_discoverable_without_enabling_it(self):
        profile = self.config / "profile"
        unit = installer.TELEMETRY_UNIT
        for filename in (
            "bin/console-rdp",
            "bin/rdpctl",
            "bin/rdp-location",
            "share/applications/io.github.alfanick.ConsoleRDP.desktop",
            "lib/systemd/user/console-rdp.service",
            f"lib/systemd/user/{unit}",
        ):
            source = profile / filename
            source.parent.mkdir(parents=True, exist_ok=True)
            source.touch()
        with patch.multiple(
            installer,
            NIX_PACKAGE=True,
            NIX_PROFILE=profile,
            NIX_MODULE=self.config / "module",
            HOME=self.config,
        ):
            installer.profile_links(True)
            link = self.config / ".local/share/systemd/user" / unit
            self.assertEqual(link.readlink(), installer.packaged_unit(unit))
            enabled = self.config / ".config/systemd/user/default.target.wants" / unit
            self.assertFalse(enabled.is_symlink())
            with patch.object(installer, "property_value", return_value=str(link)):
                installer.enable_nix_telemetry()
                installer.enable_nix_telemetry()
                self.assertEqual(enabled.readlink(), installer.packaged_unit(unit))
                self.assertFalse((self.config / ".config/systemd/user" / unit).exists())
            enabled.unlink()
            with (
                patch.object(
                    installer, "property_value", side_effect=[str(link), "0", str(link), str(os.getpid())]
                ),
                patch.object(installer, "execute") as execute,
            ):
                installer.refresh_profile_telemetry()
                execute.assert_not_called()
                installer.refresh_profile_telemetry()
                execute.assert_called_once_with("systemctl", "--user", "try-restart", unit)
            installer.profile_links(False)
            self.assertFalse(link.is_symlink())

    def test_uninstall_only_disables_packaged_telemetry(self):
        unit = installer.TELEMETRY_UNIT
        with patch.multiple(
            installer,
            NIX_PACKAGE=False,
            active_peer=Mock(return_value=False),
            confirm=Mock(return_value=True),
            geoclue=Mock(),
            session_hook=Mock(),
            desktop_fallback=Mock(),
            shortcut=Mock(),
        ):
            for managed in (True, False):
                path = installer.packaged_unit(unit) if managed else self.config / unit
                with (
                    self.subTest(managed=managed),
                    patch.object(installer, "property_value", return_value=str(path)),
                    patch.object(installer, "execute") as execute,
                ):
                    installer.uninstall(None)
                    execute.assert_any_call("systemctl", "--user", "disable", "--now", installer.UNIT)
                    if managed:
                        execute.assert_any_call("systemctl", "--user", "disable", "--now", unit)
                    else:
                        self.assertEqual(execute.call_count, 1)

    def test_ssh_session_selection(self):
        uid = os.getuid()
        local = dict(
            Seat="seat0",
            Type="x11",
            Active="yes",
            Class="user",
            User=str(uid),
            Remote="no",
            LockedHint="no",
            Desktop="i3",
            Display=":0",
        )
        env = {"DISPLAY": ":0", "XAUTHORITY": "/run/test", "PATH": "/untrusted"}
        sessions = [f"2 {uid} tester"]

        def respond(*args):
            if args[0] == "systemctl":
                return Mock(stdout=json.dumps(env), returncode=0)
            if args[1] == "list-sessions":
                return Mock(stdout="\n".join(sessions), returncode=0)
            return Mock(stdout="\n".join(f"{k}={v}" for k, v in local.items()), returncode=0)

        with (
            patch.object(installer, "run", side_effect=respond),
            patch.object(installer, "private"),
            patch.dict(os.environ, SSH_TTY="tty", DISPLAY="localhost:10.0", PATH="/safe"),
            patch.object(installer, "confirm", return_value=True) as confirm,
        ):
            installer.adopt_desktop()
            self.assertEqual(os.environ["DISPLAY"], ":0")
            self.assertEqual(os.environ["XDG_CURRENT_DESKTOP"], "i3")
            self.assertEqual(os.environ["PATH"], "/safe")
            self.assertEqual(confirm.call_count, 1)
            for key, value in (
                ("LockedHint", "yes"),
                ("Remote", "yes"),
                ("Display", ":8"),
                ("Seat", ""),
                ("Class", "greeter"),
                ("Active", "no"),
            ):
                with patch.dict(local, {key: value}), self.assertRaises(installer.SetupError):
                    installer.adopt_desktop()
            sessions.append(f"3 {uid} tester")
            with self.assertRaises(installer.SetupError):
                installer.adopt_desktop()
            sessions.pop()
            issue = self.config / "rpi-issue"
            issue.touch()
            with (
                patch.dict(local, Type="wayland", Desktop="rpd-labwc"),
                patch.object(installer, "RPI_ISSUE", issue),
                self.assertRaisesRegex(installer.SetupError, "labwc cannot reliably report screen locks"),
            ):
                installer.adopt_desktop()
            self.assertEqual(confirm.call_count, 1)
            confirm.side_effect = lambda *a: local.update(LockedHint="yes") or True
            with self.assertRaisesRegex(installer.SetupError, "changed|unlocked"):
                installer.adopt_desktop()

    def test_hyprland_local_approval_and_clipboard(self):
        self.wayland("Hyprland")
        desktop = dict(installer.DISPLAY_DEFAULTS, CONNECTOR="DP-1")
        sharing = dict(installer.DESKTOP, CLIPBOARD="1")
        with self.assertRaisesRegex(installer.SetupError, "locally"):
            installer.portal_environment(desktop, sharing)
        with (
            patch("shutil.which", return_value="/bin/zenity"),
            patch("subprocess.run", side_effect=[Mock(returncode=i) for i in (1, 0, 1, 0, 0)]) as run,
        ):
            with self.assertRaisesRegex(installer.SetupError, "declined"):
                installer.hyprland_grant(desktop, sharing)
            for expected in ("0", "1"):
                grant = installer.hyprland_grant(desktop, sharing)
                self.assertEqual(run.call_args.kwargs["env"]["GDK_BACKEND"], "wayland")
                installer.write_private(self.config / "wayland/hyprland.approval", grant)
                env = installer.portal_environment(desktop, sharing)
                self.assertEqual(env[installer.FEATURE + "CLIPBOARD"], expected)
                self.assertEqual(env[installer.FEATURE + "HYPRLAND_INPUT"], "1")
                self.assertNotIn(installer.FEATURE + "PEN", env)
            with self.assertRaisesRegex(installer.SetupError, "does not match"):
                installer.portal_environment(dict(desktop, CONNECTOR="DP-2"), sharing)

    def test_hyprland_vm_dialog_identity(self):
        root = Path(__file__).resolve().parents[2]
        matches = runpy.run_path(str(root / "nix/check-hyprland-dialog.py"))["matches"]
        window = {"mapped": True, "hidden": False}
        # Exercise the actual prompts produced by setup, including the selected output.
        with patch("shutil.which", return_value="/usr/bin/zenity"), patch("subprocess.run") as run:
            run.return_value.returncode = 0
            installer.hyprland_grant({"CONNECTOR": "Virtual-1"}, {"CLIPBOARD": "1"})
        consent, clipboard = [call.args[0] for call in run.call_args_list]
        picker = ["zenity", "--question", "--default-cancel", "--title=Share screen",
                  "--cancel-label=Cancel", "--ok-label=Share", "--text=Share Virtual-1?"]
        dialogs = dict(consent=consent, clipboard=clipboard, approval=picker)
        for prompt, args in dialogs.items():
            for expected in dialogs:
                self.assertEqual(matches(window, "zenity", args, expected), prompt == expected)
            self.assertFalse(matches(dict(window, hidden=True), "zenity", args, prompt))
            self.assertFalse(matches(dict(window, mapped=False), "zenity", args, prompt))
            self.assertFalse(matches(window, "other", args, prompt))
            self.assertFalse(matches(window, "zenity", [x for x in args if x != "--default-cancel"], prompt))
            if prompt != "clipboard":
                wrong = [x.replace("Virtual-1", "Virtual-2") for x in args]
                self.assertFalse(matches(window, "zenity", wrong, prompt))

    def test_arch_vm_keys_require_stable_focus_and_dialog_exit(self):
        cwd = Path.cwd()
        script = Path(__file__).resolve().with_name("vm") / "hypr-approve"
        (self.config / "vm.pid").touch()
        with socket.socket(socket.AF_UNIX) as sock:
            sock.bind(str(self.config / "monitor.sock"))
        same = Mock(returncode=0, stdout="123 0x1234\n")
        other = Mock(returncode=0, stdout="123 0x5678\n")
        missing = Mock(returncode=1)
        closed = Mock(returncode=0)
        keys = [b"sendkey tab 45\n", b"sendkey ret 45\n"]
        for replies, result, expected in (
            ([missing, same, other] + [same, same, same, closed] * 3, 0, keys * 3),
            ([same, same, other], "Focus changed", keys[:1]),
            ([same, same, same, missing], "did not close", keys),
            ([Mock(returncode=0, stdout="unknown")], "Could not verify", []),
        ):
            with (
                self.subTest(result=result),
                patch.dict(os.environ, VM_DIR=str(self.config), VM_DISTRO="arch"),
                patch.object(sys, "argv", [str(script)]),
                patch("socket.socket") as monitor,
                patch("subprocess.run", side_effect=replies),
                patch("time.sleep"),
                self.assertRaises(SystemExit) as outcome,
            ):
                monitor.return_value.recv.return_value = b"console-032-arch\n(qemu)"
                try:
                    runpy.run_path(str(script))
                finally:
                    os.chdir(cwd)
            self.assertIn(str(result), str(outcome.exception.code))
            commands = [call.args[0] for call in monitor.return_value.sendall.call_args_list]
            self.assertEqual(commands, [b"info name\n", *expected])

    def test_session_login_hook_is_reversible(self):
        for desktop, name, marker in [("i3", "i3/config", "#"), ("Hyprland", "hypr/hyprland.lua", "--")]:
            path = self.config / ".config" / name
            path.parent.mkdir(parents=True)
            path.write_text(f"{marker} my settings\n")
            with (
                patch.object(installer, "HOME", self.config),
                patch.dict(os.environ, XDG_CURRENT_DESKTOP=desktop),
                patch.object(installer, "confirm", return_value=True),
            ):
                installer.session_hook(True)
                installer.session_hook(True)
                self.assertEqual(path.read_text().count(f"{marker} Console RDP login"), 1)
                installer.session_hook(False)
                self.assertEqual(path.read_text(), f"{marker} my settings\n")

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
                    self.assertIn("includepkgs=console-rdp,console-rdp-web\n", repo.content())
        for osinfo in [
            {"ID": "linuxmint", "VERSION_ID": "27", "UBUNTU_CODENAME": "noble"},
            {"ID": "debian", "VERSION_ID": "12"},
            {"ID": "fedora", "VERSION_ID": "43"},
        ]:
            self.assertIsNone(installer.repository(osinfo, "x86_64"))

    def test_fedora_only_upgrades_unmodified_repo_and_rolls_back_on_failure(self):
        repo = installer.Repository("dnf", "44", self.config / "key", self.config / "console-rdp.repo")
        legacy = repo.old_fedora_content()
        self.assertIn("includepkgs=console-rdp\n", legacy)
        repo.key.touch()
        repo.file.write_text(legacy)
        written = []

        def execute(*args):
            if args[1] == "dnf":
                self.assertEqual(args[-2:], ("console-rdp", "console-rdp-web"))
                raise subprocess.CalledProcessError(1, args)
            if args[1] == "install":
                written.append(args[-2].read_text())

        with (
            patch.object(installer, "execute", side_effect=execute),
            patch.object(installer, "system_file", return_value=True),
            patch.object(installer, "verified_key"),
            patch.object(installer, "run", return_value=Mock(returncode=0)),
            patch.object(installer, "confirm", return_value=True),
        ):
            with self.assertRaises(subprocess.CalledProcessError):
                installer.update_packages(repo)
            self.assertEqual(written, [repo.content(), legacy])
            repo.file.write_text(legacy + "skip_if_unavailable=True\n")
            with self.assertRaises(installer.SetupError):
                installer.update_packages(repo)
            self.assertEqual(written, [repo.content(), legacy])

    def test_upgrades_only_installed_web_packages(self):
        for manager in ("apt", "dnf"):
            with patch.object(installer, "run", return_value=Mock(returncode=1)):
                self.assertEqual(installer.web_upgrade(manager), [])
            with patch.object(installer, "run", return_value=Mock(returncode=0, stdout="installed")):
                self.assertEqual(installer.web_upgrade(manager), ["console-rdp-web"])
        with patch.object(installer, "run", return_value=Mock(returncode=0, stdout="config-files")):
            self.assertEqual(installer.web_upgrade("apt"), [])

    def test_apt_does_not_remove_packages_and_rolls_back_own_files(self):
        repo = installer.repository({"ID": "debian", "VERSION_ID": "13"}, "aarch64")

        def execute(*args):
            if "--no-remove" in args:
                raise subprocess.CalledProcessError(100, args)

        with (
            patch.object(installer, "execute", side_effect=execute) as calls,
            patch.object(installer, "repo_files", return_value=(False, True)),
            patch.object(installer, "run", return_value=Mock(returncode=1)),
            patch.object(installer, "confirm", return_value=True),
        ):
            with self.assertRaises(subprocess.CalledProcessError):
                installer.update_packages(repo)
        calls.assert_any_call(
            "sudo",
            "apt-get",
            "--no-remove",
            "install",
            "console-rdp",
            *installer.backend_packages("apt"),
        )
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
            patch.object(installer, "shadow", return_value=self.config / "not-installed"),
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

    def test_graphics_bandwidth_range(self):
        self.assertEqual(installer.PERFORMANCE["KBPS"], "100000")
        installer.save_config("network.conf", network)
        installer.save_config(
            "sharing.conf", dict(installer.DESKTOP, LOCATION="0", INPUT="", ASPECT=""), installer.FEATURE
        )
        for rate in ("500", "26000", "100001", "250000", "4294967", "499", "4294968", "-1"):
            with self.subTest(rate=rate):
                installer.save_config(
                    "performance.conf", dict(installer.PERFORMANCE, KBPS=rate), installer.FEATURE
                )
                if 500 <= int(rate) <= 4294967:
                    self.assertEqual(installer.configuration()[2]["KBPS"], rate)
                else:
                    with self.assertRaisesRegex(installer.SetupError, "Invalid KBPS"):
                        installer.configuration()

    def test_repeated_setup_preserves_configuration(self):
        existing = dict(installer.IPAD, LOCATION="1", ASPECT="2048x1536", INPUT="2048x1536")
        tuning = dict(
            installer.PERFORMANCE, HWACCEL="0", UDP="0", KBPS="6000", EXPERIMENTAL_CODEC="hevc"
        )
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
        with (
            patch.multiple(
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
            ),
            patch.dict(os.environ, CONSOLE_RDP_PACKAGE_RESTART="fresh"),
        ):
            installer.configure()
            self.assertFalse(any("restart" in call.args for call in execute.call_args_list))
            os.environ["CONSOLE_RDP_PACKAGE_RESTART"] = "fresh"
            options.return_value = (share, dict(installer.PERFORMANCE, UDP="0"), False)
            installer.configure()
            execute.assert_called_with("systemctl", "--user", "restart", installer.UNIT)

    def test_wayland_setup_preserves_x11_index_and_existing_upgrade_prompt(self):
        self.wayland("ubuntu:GNOME")
        sharing = dict(installer.DESKTOP, LOCATION="0", INPUT="", ASPECT="")
        installer.save_config("network.conf", dict(network, MONITOR="2"))
        installer.save_config("sharing.conf", sharing, installer.FEATURE)
        installer.save_config("performance.conf", installer.PERFORMANCE, installer.FEATURE)
        installer.write_private(installer.SAM, b"testuser:::" + b"1" * 32 + b":::\n")
        execute = Mock()
        wait = Mock(return_value=True)
        with patch.multiple(
            installer,
            property_value=lambda key: {"InvocationID": "post-upgrade", "ActiveState": "active"}.get(
                key, ""
            ),
            choose_network=lambda existing, _: existing,
            addresses=lambda: [self.ip],
            monitors=Mock(side_effect=AssertionError("must not capture Xwayland")),
            portal_monitors=lambda: {"DP-2": "DP-2"},
            choose_features=lambda old, perf: (old, perf, False),
            confirm=Mock(return_value=True),
            certificate=Mock(return_value="verified"),
            desktop_fallback=Mock(),
            execute=execute,
            run=Mock(return_value=Mock(returncode=0)),
            wait_for_listener=wait,
            active_peer=Mock(return_value=False),
        ):
            installer.configure()
            self.assertEqual(installer.desktop_config()["CONNECTOR"], "DP-2")
            self.assertEqual(installer.configuration()[0]["MONITOR"], "2")
            self.assertEqual(installer.username(), "testuser")
            execute.assert_called_with("systemctl", "--user", "restart", installer.UNIT)
            execute.reset_mock()
            os.environ["CONSOLE_RDP_PACKAGE_RESTART"] = "post-upgrade"
            installer.configure()
            self.assertFalse(any("restart" in call.args for call in execute.call_args_list))
            self.assertEqual(wait.call_count, 2)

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

    def test_service_drive_link_modes(self):
        installer.write_private(installer.SAM, b"tester:::" + b"1" * 32 + b":::\n")
        with (
            patch.object(installer, "configuration") as config,
            patch.object(installer, "fingerprint"),
            patch.object(installer, "addresses", return_value=[self.ip]),
            patch.object(installer, "recover_drives") as recover,
            patch.object(subprocess, "Popen") as launch,
        ):
            launch.return_value.wait.return_value = 0
            for mode, link, expected in [("0", "0", None), ("1", "0", "recovery"), ("rw", "1", "1")]:
                with self.subTest(mode=mode, link=link):
                    recover.reset_mock()
                    sharing = dict(installer.DESKTOP, DRIVES=mode, DRIVE_LINK=link)
                    config.return_value = network, sharing, installer.PERFORMANCE
                    installer.serve()
                    env = launch.call_args.kwargs["env"]
                    self.assertEqual(env.get("FREERDP_SHADOW_DRIVE_LINK"), expected)
                    self.assertEqual(recover.called, mode != "0")

    def test_drive_recovery_only_detaches_disconnected_console_mount(self):
        link = self.config / "rdp-drives"
        target = self.config / "rdp-drives-aBC123"
        link.symlink_to(target)
        target.mkdir(mode=0o700)
        entry = (
            f"91 25 0:91 / {target} rw - fuse rdp-drives rw,user_id={os.getuid()},group_id=0\n"
        ).encode()
        with patch.object(installer, "run") as helper, patch.object(Path, "read_bytes") as mounts:
            mounts.return_value = entry
            installer.recover_drive_mount(str(self.config))  # Live target
            helper.assert_not_called()
            # getattr can still be cached on a disconnected mount. Only an
            # ENOTCONN on opening the verified mount permits detaching it.
            with patch.object(os, "open") as probe:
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
                probe.assert_not_called()
                mounts.return_value = entry
                probe.side_effect = PermissionError(errno.EACCES, "access denied")
                installer.recover_drive_mount(str(self.config))
                helper.assert_not_called()
                probe.side_effect = OSError(errno.ENOTCONN, "dead FUSE mount")
                helper.return_value.returncode = 0
                installer.recover_drive_mount(str(self.config))
                probe.assert_called_with(target, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
                helper.assert_called_once_with("fusermount3", "-uz", target, timeout=3)
            self.assertEqual(link.readlink(), target)

    def test_drive_recovery_after_stop_without_shortcut(self):
        link = self.config / ".rdp-drive-mount"
        target = self.config / "rdp-drives-XyZ123"
        link.symlink_to(target)
        entry = f"91 25 0:91 / {target} ro - fuse rdp-drives ro,user_id={os.getuid()}\n".encode()
        with (
            patch.dict(os.environ, XDG_RUNTIME_DIR=str(self.config), DISPLAY=""),
            patch.object(Path, "read_bytes", return_value=entry),
            patch.object(os, "open", side_effect=OSError(errno.ENOTCONN, "dead FUSE mount")),
            patch.object(installer, "run") as helper,
        ):
            helper.return_value.returncode = 0
            installer.dynamic_manager("recover")
            helper.assert_called_once_with("fusermount3", "-uz", target, timeout=3)
        self.assertFalse((self.config / "rdp-drives").is_symlink())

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
