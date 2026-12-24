#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""Manage only the Console RDP GeoClue integration for the invoking desktop user."""

import argparse
import os
from pathlib import Path
import pwd
import stat
import subprocess
import tempfile

SOCKET = Path("/etc/systemd/system/console-rdp-geoclue.socket")
SERVICE = SOCKET.with_name("console-rdp-geoclue@.service")
CONFIG = Path("/etc/geoclue/conf.d/90-console-rdp.conf")
PROFILE = Path("/etc/apparmor.d/usr.libexec.geoclue")
LOCAL = PROFILE.parent / "local" / PROFILE.name
RULE = b"\n  # Console RDP managed GeoClue bridge\n  /run/console-rdp-geoclue.sock rw,\n"


def files(uid, geoclue):
    return {
        CONFIG: b"[network-nmea]\nenable=true\nnmea-socket=/run/console-rdp-geoclue.sock\n",
        SOCKET: b"""[Unit]
Description=Private Console RDP position requests

[Socket]
ListenStream=/run/console-rdp-geoclue.sock
SocketUser=geoclue
SocketMode=0600
Accept=yes
MaxConnections=2
RemoveOnStop=yes

[Install]
WantedBy=sockets.target
""",
        SERVICE: f"""[Unit]
Description=Forward one on-demand position to GeoClue

[Service]
User={uid}
Environment=XDG_RUNTIME_DIR=/run/user/{uid}
ExecStart=/usr/bin/python3 -I /usr/lib/console-rdp/rdp-geoclue {geoclue}
StandardInput=socket
StandardOutput=null
UMask=0077
LimitCORE=0
NoNewPrivileges=yes
CapabilityBoundingSet=
PrivateDevices=yes
PrivateNetwork=yes
PrivateTmp=yes
ProtectSystem=strict
ProtectHome=read-only
InaccessiblePaths=-/root -/home
RestrictAddressFamilies=AF_UNIX
RestrictSUIDSGID=yes
LockPersonality=yes
""".encode(),
    }


def run(*args):
    subprocess.run(args, check=True, env={"PATH": "/usr/sbin:/usr/bin:/sbin:/bin"})


def previous(path):
    if not path.exists() and not path.is_symlink():
        return None
    st = path.lstat()
    if not stat.S_ISREG(st.st_mode) or st.st_uid or st.st_mode & 0o022 or st.st_nlink != 1:
        raise SystemExit(f"Refusing unsafe system file {path}")
    return path.read_bytes()


def write(path, data):
    if data is None:
        path.unlink(missing_ok=True)
    else:
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as out:
            try:
                out.write(data)
                out.flush()
                if path.exists():
                    os.fchmod(out.fileno(), stat.S_IMODE(path.stat().st_mode))
                else:
                    os.fchmod(out.fileno(), 0o644)
                os.replace(out.name, path)
            finally:
                Path(out.name).unlink(missing_ok=True)


def apply(enable, uid):
    expected = files(uid, pwd.getpwnam("geoclue").pw_uid)
    before = {p: previous(p) for p in expected}
    if enable and any(data is not None for data in before.values()):
        raise SystemExit("GeoClue bridge files already exist. Check the configured desktop user.")
    if not enable and before != expected:
        raise SystemExit("GeoClue files have local changes or belong to another user. Keeping them.")
    if not CONFIG.parent.is_dir():
        raise SystemExit("GeoClue with configuration fragments is required.")
    if enable:
        for path in CONFIG.parent.glob("*.conf"):
            if "nmea-socket" in path.read_text():
                raise SystemExit(f"Another GeoClue NMEA source is configured in {path}.")
        with tempfile.TemporaryDirectory() as tmp:
            for path in (SOCKET, SERVICE):
                (Path(tmp) / path.name).write_bytes(expected[path])
            run("systemd-analyze", "verify", Path(tmp) / SOCKET.name, Path(tmp) / SERVICE.name)
    desired = {p: data if enable else None for p, data in expected.items()}
    apparmor = PROFILE.exists() and Path("/sys/module/apparmor").exists()
    if apparmor or (not enable and LOCAL.exists()):
        if apparmor and "<local/usr.libexec.geoclue>" not in PROFILE.read_text():
            raise SystemExit("Unrecognized GeoClue AppArmor profile.")
        before[LOCAL] = previous(LOCAL)
        current = before[LOCAL] or b""
        if enable and RULE in current:
            raise SystemExit("Existing Console RDP AppArmor rule. Check previous installation.")
        desired[LOCAL] = current + RULE if enable else current.replace(RULE, b"") or None
    changed = []
    try:
        if not enable:
            run("systemctl", "disable", "--now", SOCKET.name)
        for path, data in desired.items():
            if before[path] != data:
                write(path, data)
                changed.append(path)
        if apparmor and LOCAL in changed:
            run("apparmor_parser", "-r", PROFILE)
        run("systemctl", "daemon-reload")
        if enable:
            run("systemctl", "enable", "--now", SOCKET.name)
        run("systemctl", "try-restart", "geoclue.service")
    except BaseException:
        if enable:
            subprocess.run(["/usr/bin/systemctl", "disable", "--now", SOCKET.name], check=False)
        for path in reversed(changed):
            write(path, before[path])
        if apparmor and LOCAL in changed:
            run("apparmor_parser", "-r", PROFILE)
        run("systemctl", "daemon-reload")
        if not enable:
            run("systemctl", "enable", "--now", SOCKET.name)
        run("systemctl", "try-restart", "geoclue.service")
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("enable", "disable"))
    parser.add_argument("uid", type=int)
    args = parser.parse_args()
    if os.geteuid() or args.uid < 1 or str(args.uid) != os.getenv("SUDO_UID"):
        raise SystemExit("Run console-rdp setup as the desktop user.")
    pwd.getpwuid(args.uid)
    apply(args.command == "enable", args.uid)


if __name__ == "__main__":
    main()
