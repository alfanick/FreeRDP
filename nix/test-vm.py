# SPDX-License-Identifier: Apache-2.0
"""NixOS VM driver. Both the desktop and the test client live in this VM."""

import json
import re
import shlex
import time
from datetime import timedelta

# Keep slow hosted runners within the portal's consent deadline. Each wait
# returns as soon as its own condition is satisfied.
WAIT = timedelta(seconds=120)
KEY_INTERVAL = timedelta(milliseconds=250)


def user(command: str) -> str:
    return (
        "runuser -u alice -- env HOME=/home/alice XDG_RUNTIME_DIR=/run/user/1000 "
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus bash -c " + shlex.quote(command)
    )


def session(command: str) -> str:
    return user("systemd-run --user --collect -q --pipe --wait bash -c " + shlex.quote(command))


def launch(name: str, command: str) -> None:
    machine.succeed(user(f"systemd-run --user --collect -q --unit={name} bash -c " + shlex.quote(command)))


def wait_dialog(pattern: str) -> None:
    # One OCR pass per poll avoids full-size, upscaled and inverted copies
    # competing with the VM for CPU while its authorization timer is running.
    deadline = time.monotonic() + WAIT.total_seconds()
    while True:
        text = machine.get_screen_text()
        if re.search(pattern, text, re.IGNORECASE):
            return
        if time.monotonic() >= deadline:
            raise AssertionError(f"Waiting for {pattern!r} on {desktop}. Last screen text: {text!r}")
        time.sleep(0.5)


def approve_zenity(prompt: str) -> None:
    # Software rendering can leave the body unreadable to OCR. Require
    # the exact prompt and check that the same window still has focus.
    check = user(f"python3 /etc/check-hyprland-dialog.py {prompt}")
    machine.wait_until_succeeds(check, timeout=WAIT)
    identity = machine.succeed(check).strip()
    machine.screenshot(prompt + "-" + desktop)
    assert identity and machine.succeed(check).strip() == identity
    machine.send_key("tab", delay=KEY_INTERVAL)
    assert machine.succeed(check).strip() == identity
    machine.send_key("ret")


def authorize() -> None:
    if desktop in ("xfce", "i3"):
        return
    machine.wait_until_succeeds(
        "grep -Fx state=authorizing /run/user/1000/console-rdp-portal.status", timeout=WAIT
    )
    if desktop in ("gnome", "plasma"):
        # The portal status changes before the compositor maps the dialog.
        # Wait for the actual prompt on slow builders, then follow its tab
        # order independently of window placement and screen geometry.
        wait_dialog(r"remote\s+(control|desktop|interaction)")
        machine.screenshot("approval-" + desktop)
        if desktop == "plasma":
            keys = ("tab", "tab", "spc")  # Focus Allow
        else:
            # Enable Allow Remote Interaction, then activate Share.
            keys = ("tab", "spc", "shift-tab", "shift-tab", "ret")
        for key in keys:
            machine.send_key(key, delay=KEY_INTERVAL)
    elif desktop == "hyprland":
        approve_zenity("approval")
    machine.wait_until_succeeds("grep -Fx state=ready /run/user/1000/console-rdp-portal.status", timeout=WAIT)


def desktop_ready() -> None:
    machine.start()
    machine.wait_for_unit("multi-user.target")
    machine.wait_until_succeeds("test -S /run/user/1000/bus", timeout=WAIT)
    variable = "DISPLAY" if desktop in ("xfce", "i3") else "WAYLAND_DISPLAY"
    machine.wait_until_succeeds(user(f"systemctl --user show-environment | grep '^{variable}='"), timeout=WAIT)
    machine.fail(user("systemctl --user is-active --quiet console-rdp.service"))
    machine.fail(user("systemctl --user is-active --quiet console-rdp-telemetry.service"))
    machine.succeed("test -u /run/wrappers/bin/fusermount3")
    if desktop == "i3":
        # Dismiss the first-login i3 config wizard before testing remote keys.
        machine.wait_until_succeeds(session("xdotool getdisplaygeometry"), timeout=WAIT)
        wait_dialog(r"generate\s+a\s+config|will\s+use\s+the\s+defaults")
        machine.send_key("esc")
        machine.wait_until_fails("pgrep -u alice i3-config", timeout=WAIT)
        machine.succeed("test ! -e /etc/console-rdp/module")
        machine.succeed(
            user(f"mkdir -p ~/.local/state/console-rdp; ln -s {package} ~/.local/state/console-rdp/profile")
        )
    else:
        machine.succeed("test -e /run/current-system/sw/share/applications/io.github.alfanick.ConsoleRDP.desktop")
    if desktop == "gnome":
        wait_dialog(r"welcome\s+to\s+NixOS|take\s+tour")
        machine.send_key("ret", delay=timedelta(milliseconds=500))  # Skip the welcome tour
        machine.send_key("esc")  # Leave the overview
    elif desktop == "plasma":
        machine.wait_until_succeeds(user("systemctl --user is-active plasma-plasmashell.service"), timeout=WAIT)
    elif desktop == "xfce":
        machine.wait_until_succeeds("pgrep -u alice xfwm4", timeout=WAIT)
    elif desktop == "hyprland" or probe:
        machine.wait_until_succeeds(session("wayland-info >/dev/null"), timeout=WAIT)
    machine.screenshot("login-" + desktop)


def provision() -> None:
    # Test-only disposable secrets are generated by the guest, never a derivation.
    script = r"""
import importlib.util
import os
import pathlib
import secrets
import sys
os.umask(0o077)
module = pathlib.Path('/etc/console-rdp/module')
profile = pathlib.Path.home() / '.local/state/console-rdp/profile'
path = (module.read_text().strip() if module.exists() else str(profile)) + '/lib/console-rdp/console-rdp-setup.py'
spec = importlib.util.spec_from_file_location("setup", path)
s = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = s
spec.loader.exec_module(s)
assert s.NIX_PACKAGE
os.environ["PATH"] = s.SYSTEM_PATH
for directory in (s.CONFIG, s.TLS.parent, s.TLS):
    directory.mkdir(0o700, parents=True, exist_ok=True)
address = s.Address("lo", "127.0.0.1")
password = secrets.token_hex(16)
s.write_private(s.SAM, s.sam_record("tester", password.encode()))
s.write_private(s.HOME / "vm-password", (password + "\n").encode())
s.certificate(address)
desktop = s.DISPLAY_DEFAULTS.copy()
if s.wayland_session():
    name = s.portal_display()
    outputs = s.portal_monitors()
    assert outputs
    desktop.update(BACKEND="portal", CONNECTOR=next(iter(outputs)))
else:
    assert s.x11_depth() == 24
    assert "0" in s.monitors()
    desktop["BACKEND"] = "x11"
s.save_config("desktop.conf", desktop)
s.save_config("network.conf", dict(INTERFACE="lo", ADDRESS=address.ip, PORT="39382", MONITOR="0"))
sharing = dict(s.DESKTOP, DRIVES="rw", DRIVE_LINK="1", ASPECT="", INPUT="", LOCATION="0")
if s.wayland_session() and s.portal_display() == "Hyprland":
    directory = s.CONFIG / "wayland"
    directory.mkdir(0o700)
    os.environ["GSK_RENDERER"] = "cairo"  # software-only test GPU
    grant = s.hyprland_grant(desktop, sharing)
    s.write_private(directory / "hyprland.approval", grant)
s.save_config("sharing.conf", sharing, s.FEATURE)
s.save_config("performance.conf", dict(s.PERFORMANCE, HWACCEL="0", UDP="0"), s.FEATURE)
s.configuration()
s.profile_links(True)
if not s.module_managed():
    assert s.packaged_unit().is_file()
    s.profile_links(False)
    assert not (s.HOME / '.local/bin/console-rdp').is_symlink()
    s.profile_links(True)
    assert (s.HOME / '.local/bin/console-rdp').samefile(s.stable_command())
"""
    command = "python3 - <<'PY'\n" + script + "\nPY"
    if desktop == "hyprland":
        launch("rdp-setup", command)
        approve_zenity("consent")
        machine.wait_until_succeeds(user("test -f ~/.config/console-rdp/wayland/hyprland.approval"), timeout=WAIT)
        machine.wait_until_succeeds(user("test -f ~/.config/console-rdp/performance.conf"), timeout=WAIT)
    else:
        machine.succeed(session(command))
    if desktop == "i3":
        machine.succeed(user("~/.local/bin/console-rdp --help; systemctl --user daemon-reload"))
        machine.succeed(user("systemctl --user enable console-rdp.service"))
    else:
        # The managed service respects a per-user uninstall across logins.
        machine.succeed(user("touch ~/.config/console-rdp/disabled; systemctl --user start console-rdp.service"))
        machine.fail(user("systemctl --user is-active --quiet console-rdp.service"))
        machine.succeed(user("rm ~/.config/console-rdp/disabled"))
    machine.fail(user("systemctl --user is-enabled --quiet console-rdp-telemetry.service"))
    machine.succeed(user("systemctl --user start console-rdp.service"))


def connected() -> None:
    machine.wait_until_succeeds("ss -Hnlt 'sport = :39382' | grep -F '127.0.0.1'", timeout=WAIT)
    launch(
        "rdp-target",
        """exec xterm -geometry 150x60+0+0 -title ConsoleRDPTest -e \
bash -c 'read -r value; echo "$value" > "$HOME/rdp-received"; exec sleep infinity'""",
    )
    machine.wait_until_succeeds(session("xdotool search --onlyvisible --name '^ConsoleRDPTest$'"), timeout=WAIT)
    launch(
        "rdp-client",
        """
set -eu
mkdir -p "$HOME/guest-drive"
echo client-data > "$HOME/guest-drive/input"
export DISPLAY=:91
Xvfb "$DISPLAY" -ac -nolisten tcp -screen 0 1280x960x24 &
timeout 120 bash -c 'until xdotool getdisplaygeometry; do sleep .1; done'
exec xfreerdp /v:127.0.0.1:39382 /u:tester /d: /from-stdin /cert:ignore /sec:nla \
/drive:vm,"$HOME/guest-drive" /size:1024x768 -clipboard < "$HOME/vm-password"
""",
    )
    # Check graphics delivery as well as authentication and input.
    status = "PATH=$HOME/.local/bin:$PATH rdpctl status --json"
    frames = 'import json,sys; assert json.load(sys.stdin)["frames"] > 0'
    machine.wait_until_succeeds(user(status + " | python3 -c " + shlex.quote(frames)), timeout=WAIT)
    machine.wait_until_succeeds(user("DISPLAY=:91 xdotool search --onlyvisible --class xfreerdp"), timeout=WAIT)
    machine.screenshot("connected-" + desktop)


def telemetry_status(enabled: bool) -> None:
    status = json.loads(machine.succeed(user(f"{package}/bin/rdpctl telemetry status --json")))
    assert status["enabled"] == enabled and status["active"] == enabled, status
    if enabled:
        assert status["url"] == "http://127.0.0.1:9339/metrics", status


def telemetry_sample(up: int, active: int) -> None:
    script = f"""
import urllib.request
with urllib.request.urlopen('http://127.0.0.1:9339/metrics', timeout=3) as response:
    fields = dict(line.split()[:2] for line in response.read().decode().splitlines()
                  if line.startswith("console_rdp_") and "{{" not in line)
assert float(fields['console_rdp_server_up']) == {up}
if {up}:
    assert float(fields['console_rdp_sessions_active']) == {active}
    assert float(fields['console_rdp_sessions_total']) == 1
"""
    machine.wait_until_succeeds(user("python3 -c " + shlex.quote(script)), timeout=WAIT)


def interaction() -> None:
    machine.succeed(
        user("""
set -eu
export DISPLAY=:91
wid=$(xdotool search --onlyvisible --class xfreerdp | head -1)
xdotool windowfocus --sync "$wid"
xdotool key --delay 100 r d p v m Return
""")
    )
    machine.wait_until_succeeds(user("grep -Fx rdpvm /home/alice/rdp-received"), timeout=WAIT)
    mount = "/run/user/1000/rdp-drives/vm-1"
    machine.wait_until_succeeds(user(f"grep -Fx client-data {mount}/input"), timeout=WAIT)
    machine.succeed(user(f"echo server-data > {mount}/output"))
    machine.wait_until_succeeds(user("grep -Fx server-data /home/alice/guest-drive/output"), timeout=WAIT)
    # The standalone i3 profile and managed Plasma module have different
    # systemd lookup paths. Exercise opt-in on an already connected desktop.
    check_metrics = desktop in ("i3", "plasma")
    if check_metrics:
        telemetry_status(False)
        machine.succeed(user(f"{package}/bin/rdpctl telemetry on"))
        telemetry_status(True)
        machine.succeed(user(
            "test ! -L ~/.config/systemd/user/console-rdp-telemetry.service && "
            "test -f ~/.config/systemd/user/default.target.wants/console-rdp-telemetry.service"
        ))
        telemetry_sample(1, 1)
        machine.succeed(user("systemctl --user restart console-rdp-telemetry.service"))
        telemetry_sample(1, 1)
        machine.succeed(user("systemctl --user stop rdp-client.service"))
        telemetry_sample(1, 0)
    machine.succeed(user("systemctl --user stop console-rdp.service"))
    machine.wait_until_fails("ss -Hnlt 'sport = :39382' | grep .", timeout=WAIT)
    if check_metrics:
        telemetry_sample(0, 0)
        machine.succeed(user(f"{package}/bin/rdpctl telemetry off"))
        telemetry_status(False)
        machine.wait_until_fails("ss -Hnlt 'sport = :9339' | grep .", timeout=WAIT)
        machine.succeed(user(f"{package}/bin/rdpctl telemetry on"))
        telemetry_status(True)
        machine.succeed(user(f"{package}/bin/rdpctl telemetry off"))


# Run the stages separately to make portal negotiation failures diagnosable.
desktop_ready()
if probe:
    result = machine.execute(session("console-rdp doctor --json"))
    report = json.loads(result[1])
    assert result[0] == 1 and report["ready"] is False
    assert report["checks"]["Wayland"]["status"] == "blocked"
    assert report["checks"]["server"]["status"] == "ok"
    machine.fail(user("systemctl --user is-active --quiet console-rdp.service"))
else:
    provision()
    authorize()
    connected()
    interaction()
