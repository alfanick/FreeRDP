#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""Install, configure and run Console RDP from your Linux desktop."""

import argparse
import ctypes
import errno
import getpass
import ipaddress
import json
import os
from pathlib import Path
import platform
import pwd
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import warnings
from contextlib import ExitStack
from dataclasses import dataclass

BASE = "https://alfanick.github.io/FreeRDP"
FINGERPRINT = "F74988044310FCCBF47A968253D3BEA044B61822"
NIX_PACKAGE = False  # set at build time, never from user environment
LIB = Path("/usr/lib/console-rdp")
SCRIPT = LIB / "console-rdp-setup.py"
UNIT = "console-rdp.service"
TELEMETRY_UNIT = "console-rdp-telemetry.service"
HOME = Path.home()
USER_RUNTIME = Path("/run/user") / str(os.getuid())
CONFIG = HOME / ".config/console-rdp"
TLS = CONFIG / "freerdp/shadow"
SAM = CONFIG / "SAM"
KEY = TLS / "shadow.key"
CERT = TLS / "shadow.crt"
DRIVES = HOME / "RDP-Drives"
GEO_UNIT = Path("/etc/systemd/system/console-rdp-geoclue@.service")
NIX_PROFILE = HOME / ".local/state/console-rdp/profile"
NIX_MODULE = Path("/etc/console-rdp/module")
PACMAN_CONF = Path("/etc/pacman.conf")
PACMAN_INCLUDE = "Include = /etc/pacman.d/console-rdp.conf"
PACMAN_OWNER = Path("/etc/pacman.d/console-rdp.key-owner")
OMA_HOOK = HOME / ".config/omarchy/hooks/pre-refresh-pacman.d/console-rdp"
OMA_BIN = Path("/usr/share/omarchy/bin")
RPI_ISSUE = Path("/etc/rpi-issue")
PI_LABWC = {"LABWC", "RPD-LABWC"}
PI_LABWC_HINT = (
    "Raspberry Pi OS labwc cannot reliably report screen locks. "
    "Run sudo raspi-config, choose Advanced Options > Wayland > X11 (Openbox), "
    "reboot, sign in and run setup again. "
    "https://github.com/alfanick/FreeRDP/blob/x11-console/docs/console-rdp/raspberry-pi.md"
)
FEATURE = "FREERDP_SHADOW_"
SYSTEM_PATH = "/usr/bin:/usr/sbin:/bin:/sbin"


class SetupError(Exception):
    pass


def run(*args, timeout=15):
    """Collect machine-readable diagnostics only. No prompts."""
    return subprocess.run(
        args,
        capture_output=True,
        text=True,
        errors="replace",
        stdin=subprocess.DEVNULL,
        timeout=timeout,
        env=dict(os.environ, LC_ALL="C"),
    )


def execute(*args):
    subprocess.run(args, check=True)


def confirm(prompt, default=False):
    while True:
        choice = input(f"{prompt} [{'Y/n' if default else 'y/N'}] ").strip().lower()
        if not choice:
            return default
        if choice in ("y", "n", "yes", "no"):
            return choice[0] == "y"
        print("Enter y or n.")


def menu(prompt, options, default=0):
    print("\n" + prompt)
    for n, label in enumerate(options, 1):
        print(f"  {n}. {label}")
    while True:
        choice = input(f"Choose [{default + 1}] ").strip()
        if not choice:
            return default
        if choice.isdecimal() and 0 < int(choice) <= len(options):
            return int(choice) - 1
        print(f"Enter a number from 1 to {len(options)}.")


@dataclass(frozen=True)
class Repository:
    manager: str
    release: str
    key: Path
    file: Path

    def content(self):
        if self.manager == "pacman":
            return (
                "[console-rdp]\nSigLevel = Required TrustedOnly\n"
                f"Server = {BASE}/pacman/{self.release}/$arch\n"
            )
        if self.manager == "apt":
            return (
                f"Types: deb\nURIs: {BASE}/apt/{self.release}/\nSuites: ./\n"
                f"Architectures: amd64 arm64\nSigned-By: {self.key}\n"
            )
        return (
            "[console-rdp]\nname=Console RDP\n"
            f"baseurl={BASE}/rpm/{self.release}/$basearch/\n"
            f"enabled=1\ngpgcheck=1\nrepo_gpgcheck=1\ngpgkey=file://{self.key}\n"
            "includepkgs=console-rdp,console-rdp-web\n"
        )

    def old_fedora_content(self):
        if self.manager == "dnf":
            return self.content().replace("includepkgs=console-rdp,console-rdp-web\n", "includepkgs=console-rdp\n")
        return None


def apt_architecture_matches(machine):
    # A Raspberry Pi OS armhf installation may be running an aarch64 kernel.
    native = run("dpkg", "--print-architecture")
    expected = {"aarch64": "arm64", "x86_64": "amd64"}.get(machine)
    return native.returncode == 0 and native.stdout.strip() == expected


def repository(info, machine):
    if machine not in ("x86_64", "aarch64"):
        return None
    distro, version = info.get("ID"), info.get("VERSION_ID", "")
    if distro == "nixos" and version.split(".")[:2] == ["26", "11"] and NIX_PACKAGE:
        return Repository("nix", "26.11", NIX_PROFILE, NIX_MODULE)
    if distro in ("arch", "omarchy") and machine == "x86_64":
        lane = "arch"
        if distro == "omarchy" or OMA_BIN.is_dir() or Path("/usr/bin/omarchy").exists():
            channel = OMA_BIN / "omarchy-channel-current"
            if not channel.is_file():
                return None
            env = dict(os.environ, PATH=f"{OMA_BIN}:{SYSTEM_PATH}")
            env.setdefault("OMARCHY_PATH", str(OMA_BIN.parent))
            check = subprocess.run([channel], capture_output=True, text=True, timeout=10, env=env)
            if check.returncode or check.stdout.strip() != "stable":
                return None
            lane = "omarchy"
        return Repository(
            "pacman", lane, Path("/etc/pacman.d/console-rdp.asc"), Path("/etc/pacman.d/console-rdp.conf")
        )
    if distro == "fedora" and version in ("44", "45"):
        return Repository(
            "dnf",
            version,
            Path("/etc/pki/rpm-gpg/RPM-GPG-KEY-console-rdp"),
            Path("/etc/yum.repos.d/console-rdp.repo"),
        )
    if distro == "ubuntu":
        suite = {"24.04": "noble", "26.04": "resolute"}.get(version)
    elif distro == "linuxmint":
        suite = {"22": "noble", "27": "resolute"}.get(version.split(".")[0])
        if info.get("UBUNTU_CODENAME", suite) != suite:
            return None
    elif version == "13" and (distro == "debian" or (distro == "raspbian" and machine == "aarch64")):
        suite = "trixie"
    else:
        return None
    if suite:
        return Repository(
            "apt",
            suite,
            Path("/etc/apt/keyrings/console-rdp.asc"),
            Path("/etc/apt/sources.list.d/console-rdp.sources"),
        )
    return None


def verified_key(path, folder):
    check = run(
        "gpg",
        "--no-options",
        "--homedir",
        folder,
        "--batch",
        "--with-colons",
        "--show-keys",
        path,
    )
    keys = []
    previous = None
    for line in check.stdout.splitlines():
        fields = line.split(":")
        if fields[0] == "pub":
            keys.append(None)
        if fields[0] == "fpr" and previous == "pub" and len(fields) > 9:
            keys[-1] = fields[9]
        previous = fields[0]
    if check.returncode or keys != [FINGERPRINT]:
        raise SetupError(f"Repository key mismatch. Expected {FINGERPRINT}.")


def system_file(path):
    if not path.is_symlink() and not path.exists():
        return False
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_uid or info.st_mode & 0o022:
        raise SetupError(f"Unexpected ownership, type or permissions for {path}.")
    return True


def repo_files(repo, tmp):
    """Refuse to take over another repository or signing key."""
    exists = system_file(repo.file)
    if exists and repo.file.read_text() not in (repo.content(), repo.old_fedora_content()):
        raise SetupError(f"Existing {repo.file} differs. Inspect this repository before continuing.")
    installed = system_file(repo.key)
    if installed:
        verified_key(repo.key, tmp)
    return exists, installed


def backend_packages(manager):
    # The package accepts either complete library set. Tell the solver which
    # one to use for this desktop, including when both sessions are installed.
    if manager == "pacman":
        return ["console-rdp-wayland" if wayland_session() else "console-rdp-x11"]
    if manager == "apt":
        if wayland_session():
            return ["libei1", "libwayland-client0", "libxkbcommon0"]
        return [
            "libx11-6",
            "libxext6",
            "libxinerama1",
            "libxrandr2",
            "libxdamage1",
            "libxfixes3",
            "libxtst6",
            "libxcb-xfixes0",
            "libxcb1",
            "libxkbfile1",
        ]
    if wayland_session():
        return ["libei", "libwayland-client", "libxkbcommon"]
    return [
        "libX11",
        "libXext",
        "libXinerama",
        "libXrandr",
        "libXdamage",
        "libXfixes",
        "libXtst",
        "libxcb",
        "libxkbfile",
    ]


def backend_loads():
    try:
        version = run(shadow(), "/version")
        return "FreeRDP version " in version.stdout + version.stderr
    except (OSError, subprocess.TimeoutExpired):
        return False


def ensure_backend(repo):
    if backend_loads():
        return
    if repo and repo.manager == "pacman":
        update_packages(repo)
        return
    if not repo or NIX_PACKAGE or not shadow().is_file():
        raise SetupError("Install the current Console RDP package with setup.sh.")
    packages = backend_packages(repo.manager)
    print(f"The selected backend needs these libraries: {' '.join(packages)}")
    if not confirm("Install the missing libraries with the package manager?", True):
        raise SetupError("Required libraries missing.")
    if repo.manager == "apt":
        execute("sudo", "apt-get", "--no-remove", "install", *packages)
    else:
        execute("sudo", "dnf", "--setopt=obsoletes=False", "install", *packages)
    if not backend_loads():
        raise SetupError(f"{shadow()} failed to load. Reinstall the Console RDP package.")


def pacman_hook():
    # Omarchy restores the vendor pacman.conf on channel changes.
    return f"""#!/usr/bin/env bash
# Managed by Console RDP
set -eu
[[ -r /etc/pacman.d/console-rdp.conf ]] || exit 0
grep -Fqx '{PACMAN_INCLUDE}' /etc/pacman.conf && exit 0
channel=$(omarchy-channel-current)
if [[ $channel == stable ]]; then
  printf '\\n%s\\n' '{PACMAN_INCLUDE}' | sudo tee -a /etc/pacman.conf >/dev/null
else
  echo "Console RDP requires Omarchy stable. Repository disabled." >&2
fi
"""


def pacman_unlink():
    if system_file(PACMAN_CONF) and PACMAN_INCLUDE in PACMAN_CONF.read_text().splitlines():
        execute("sudo", "sed", "-i", r"\|^Include = /etc/pacman\.d/console-rdp\.conf$|d", PACMAN_CONF)


def pacman_untrust():
    if system_file(PACMAN_OWNER) and PACMAN_OWNER.read_text().strip() == FINGERPRINT:
        execute("sudo", "pacman-key", "--delete", FINGERPRINT)
        execute("sudo", "rm", "--", PACMAN_OWNER)


def pacman_install(repo, tmp, rollback):
    if not system_file(PACMAN_CONF):
        raise SetupError("Missing pacman configuration.")
    config = PACMAN_CONF.read_text()
    if re.search(r"(?m)^\s*\[console-rdp\]", config):
        raise SetupError("Another Console RDP repository is already configured.")
    if repo.release == "omarchy":
        if OMA_HOOK.is_symlink() or (OMA_HOOK.exists() and OMA_HOOK.read_text() != pacman_hook()):
            raise SetupError(f"Cannot replace existing {OMA_HOOK}.")
        if not OMA_HOOK.exists():
            OMA_HOOK.parent.mkdir(parents=True, exist_ok=True)
            with OMA_HOOK.open("x") as hook:
                hook.write(pacman_hook())
            OMA_HOOK.chmod(0o700)
            rollback.callback(OMA_HOOK.unlink, missing_ok=True)
    if run("sudo", "pacman-key", "--list-keys", FINGERPRINT).returncode:
        if system_file(PACMAN_OWNER):
            raise SetupError("Existing key ownership marker needs inspection.")
        marker = Path(tmp) / "key-owner"
        marker.write_text(FINGERPRINT + "\n")
        execute("sudo", "pacman-key", "--add", repo.key)
        execute("sudo", "install", "-Dm0644", marker, PACMAN_OWNER)
        rollback.callback(pacman_untrust)
        execute("sudo", "pacman-key", "--lsign-key", FINGERPRINT)
    if PACMAN_INCLUDE not in config.splitlines():
        subprocess.run(
            ["sudo", "tee", "-a", PACMAN_CONF],
            text=True,
            input="\n" + PACMAN_INCLUDE + "\n",
            stdout=subprocess.DEVNULL,
            check=True,
        )
        rollback.callback(pacman_unlink)
    # Refresh just the independently signed project index. Leave the distro's
    # own indexes untouched to avoid partial upgrades on rolling systems.
    execute("sudo", "pacman", "--config", repo.file, "--arch", "x86_64", "-Sy")
    # Backends and the optional browser package require the same pkgrel.
    packages = ["console-rdp", *backend_packages("pacman")]
    for name in ("console-rdp-x11", "console-rdp-wayland", "console-rdp-web"):
        if name not in packages and not run("pacman", "-Q", name).returncode:
            packages.append(name)
    try:
        execute("sudo", "pacman", "-S", "--needed", *(f"console-rdp/{name}" for name in packages))
    except subprocess.CalledProcessError as error:
        upgrade = "omarchy-update" if repo.release == "omarchy" else "sudo pacman -Syu"
        raise SetupError(
            "Package installation did not complete. If dependencies are out of date, "
            f"run {upgrade} to update your system and retry setup."
        ) from error


def web_upgrade(manager):
    """Include the exact-version companion in upgrades only if already installed."""
    name = "console-rdp-web"
    if manager == "apt":
        state = run("dpkg-query", "-W", "-f=${db:Status-Status}", name)
        installed = state.returncode == 0 and state.stdout.strip() == "installed"
    else:
        installed = run("rpm", "-q", name).returncode == 0
    return [name] if installed else []


def update_packages(repo):
    print(f"\nSigned {repo.manager.upper()} repository  {BASE}\nSigning key  {FINGERPRINT}")
    print("This installs or upgrades console-rdp and its dependencies for the system.")
    print("The RDP server runs as your desktop user through systemd --user.")
    print("An upgrade restarts running Console RDP services for all users.")
    print("Clients will disconnect. Finish any transfers and reconnect after the upgrade.")
    if repo.manager == "pacman":
        print(f"This trusts the project signing key system-wide in pacman and adds {repo.file}.")
        print(
            "Setup refreshes only the Console RDP repository. Review the package transaction before accepting."
        )
        print("If dependencies are out of date, a full system update may be required.")
        if repo.release == "omarchy":
            print(f"Omarchy stable will manage updates. The refresh hook is {OMA_HOOK}.")
    if not confirm("Continue with the package manager?", True):
        raise SetupError("Installation cancelled.")
    execute("sudo", "-v")
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as rollback:
        exists, installed = repo_files(repo, tmp)
        if not installed:
            key = Path(tmp) / "signing-key.asc"
            execute(
                "curl",
                "-qfsSL",
                "--proto",
                "=https",
                "--proto-redir",
                "=https",
                "--retry",
                "3",
                "--max-time",
                "60",
                "-o",
                key,
                BASE + "/signing-key.asc",
            )
            verified_key(key, tmp)
            execute("sudo", "install", "-Dm0644", key, repo.key)
            rollback.callback(execute, "sudo", "rm", "-f", "--", repo.key)
        if not exists or (repo.manager == "dnf" and repo.file.read_text() == repo.old_fedora_content()):
            source = Path(tmp) / repo.file.name
            source.write_text(repo.content())
            execute("sudo", "install", "-Dm0644", source, repo.file)
            if exists:
                old = Path(tmp) / "old.repo"
                old.write_text(repo.old_fedora_content())
                rollback.callback(execute, "sudo", "install", "-Dm0644", old, repo.file)
            else:
                rollback.callback(execute, "sudo", "rm", "-f", "--", repo.file)
        if repo.manager == "pacman":
            pacman_install(repo, tmp, rollback)
        elif repo.manager == "apt":
            execute("sudo", "apt-get", "-o", "APT::Update::Error-Mode=any", "update")
            execute("sudo", "apt-get", "--no-remove", "install", "console-rdp",
                    *web_upgrade("apt"), *backend_packages("apt"))
        else:
            action = "install" if run("rpm", "-q", "console-rdp").returncode else "upgrade"
            execute(
                "sudo",
                "dnf",
                "--refresh",
                "--setopt=obsoletes=False",
                action,
                "console-rdp",
                *web_upgrade("dnf"),
                *(backend_packages("dnf") if action == "install" else []),
            )
        # A successful transaction may already have installed shared files.
        # Keep its update and signature configuration if diagnostics fail.
        rollback.pop_all()
        if not shadow().is_file() or not SCRIPT.is_file():
            raise SetupError("Package installation did not complete.")


def remove_package(repo):
    with tempfile.TemporaryDirectory() as tmp:
        exists, installed = repo_files(repo, tmp)
    if repo.manager == "pacman":
        packages = [
            p
            for p in ("console-rdp", "console-rdp-wayland", "console-rdp-x11", "console-rdp-web")
            if not run("pacman", "-Q", p).returncode
        ]
        if packages:
            execute("sudo", "pacman", "-R", *packages)
        if SCRIPT.exists():
            raise SetupError("Package still present. Keeping repository files.")
        pacman_unlink()
        if OMA_HOOK.is_file() and not OMA_HOOK.is_symlink() and OMA_HOOK.read_text() == pacman_hook():
            OMA_HOOK.unlink()
        pacman_untrust()
    elif repo.manager == "apt":
        execute("sudo", "apt-get", "remove", "console-rdp")
    else:
        execute("sudo", "dnf", "remove", "--no-autoremove", "console-rdp")
    if shadow().exists():
        raise SetupError("Package still present. Keeping repository files.")
    if exists:
        execute("sudo", "rm", "--", repo.file)
    if installed:
        execute("sudo", "rm", "--", repo.key)


@dataclass(frozen=True)
class Address:
    interface: str
    ip: str

    @property
    def version(self):
        return ipaddress.ip_address(self.ip).version

    @property
    def host(self):
        return f"[{self.ip}]" if self.version == 6 else self.ip

    @property
    def kind(self):
        address = ipaddress.ip_address(self.ip)
        if address.is_global:
            return "public address"
        if self.interface == "tailscale0":
            return "Tailscale"
        if address.is_loopback:
            return "local only"
        return "private network"


def addresses():
    result = run("ip", "-j", "address", "show", "up")
    if result.returncode:
        raise SetupError("Could not enumerate network devices with iproute2.")
    found = []
    for item in json.loads(result.stdout):
        name = item.get("ifname", "")
        if not re.fullmatch(r"[\w.:-]{1,15}", name, re.ASCII):
            continue
        for record in item.get("addr_info", []):
            if record["family"] not in ("inet", "inet6"):
                continue
            ip = ipaddress.ip_address(record["local"])
            if (
                ip.is_multicast
                or ip.is_unspecified
                or ip.is_link_local
                or ip.is_reserved
                and not ip.is_loopback
            ):
                continue
            if any(record.get(k) for k in ("tentative", "deprecated", "dadfailed", "temporary")):
                continue
            found.append(Address(name, str(ip)))
    # VPN first, then private LAN, loopback, finally routable public addresses.
    priority = ["Tailscale", "private network", "local only", "public address"]
    return sorted(found, key=lambda a: (priority.index(a.kind), a.version, a.interface, a.ip))


def resolve(network, choices):
    name, address = network["INTERFACE"], network["ADDRESS"]
    candidates = [a for a in choices if a.interface == name and address in (a.ip, f"auto{a.version}")]
    if len(candidates) != 1:
        raise SetupError(
            f"Need one matching address on {name} for {address}. No other interface will be used."
        )
    if address.startswith("auto") and candidates[0].kind == "public address":
        raise SetupError(f"{name} now has a public address. Select it explicitly in console-rdp setup.")
    return candidates[0]


def choose_network(old, choices):
    if not choices:
        raise SetupError("No usable network addresses. Bring up your chosen interface and retry.")
    if shutil.which("tailscale") and not any(a.kind == "Tailscale" for a in choices):
        print("Tailscale is installed but has no active interface. Connect it first to use Tailscale.")
    if old:
        try:
            selected = resolve(old, choices)
        except SetupError as error:
            print(error)
            if not confirm("Choose a different listener?"):
                raise
        else:
            choices = [selected] + [a for a in choices if a != selected]
    index = menu(
        "Where can clients reach this desktop?",
        [f"{a.interface}  {a.ip}  ({a.kind})" for a in choices],
    )
    current = choices[index]
    if current.kind == "public address" and not confirm(
        "This address may be reachable over the internet. Continue on this interface?"
    ):
        raise SetupError("Choose a private network or VPN.")
    unique = sum(a.interface == current.interface and a.version == current.version for a in choices) == 1
    follow = (
        current.kind != "public address"
        and unique
        and confirm(
            f"Follow address changes on {current.interface} (IPv{current.version})?",
            old.get("ADDRESS", "auto" if current.kind == "Tailscale" else "").startswith("auto"),
        )
    )
    while True:
        default = old.get("PORT", "3389")
        port = input(f"RDP port [{default}] ").strip() or default
        if port.isascii() and port.isdecimal() and 1024 <= int(port) <= 65535:
            break
        print("Use a port from 1024 to 65535.")
    return dict(
        INTERFACE=current.interface,
        ADDRESS=f"auto{current.version}" if follow else current.ip,
        PORT=str(int(port)),
    )


BACKENDS = {"auto", "portal", "x11"}
DISPLAY_DEFAULTS = dict(BACKEND="auto", CONNECTOR="auto", PEN="0")
CONNECTOR = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.:-]{0,254}", re.ASCII)


def desktop_config():
    """Absent on an upgraded X11 install. Keep its monitor index in network.conf."""
    path = CONFIG / "desktop.conf"
    if not path.exists() and not path.is_symlink():
        return DISPLAY_DEFAULTS.copy()
    private(CONFIG, True)
    settings = read_config("desktop.conf", set(DISPLAY_DEFAULTS), defaults=DISPLAY_DEFAULTS)
    if (
        settings["BACKEND"] not in BACKENDS
        or settings["PEN"] not in ("0", "1")
        or not CONNECTOR.fullmatch(settings["CONNECTOR"])
    ):
        raise SetupError(f"Invalid desktop settings in {path}.")
    return settings


def adopt_desktop():
    """Avoid importing a forwarded DISPLAY into the desktop or selecting another user's seat."""
    if not (os.getenv("SSH_CONNECTION") or os.getenv("SSH_TTY")):
        return
    uid = str(os.getuid())
    runtime = USER_RUNTIME
    private(runtime, True)
    # SSH may not have pam_systemd. Only use the local user's own manager.
    os.environ.update(XDG_RUNTIME_DIR=str(runtime), DBUS_SESSION_BUS_ADDRESS=f"unix:path={runtime}/bus")

    def session():
        listing = run("loginctl", "list-sessions", "--no-legend", "--no-pager")
        if listing.returncode:
            raise SetupError("Cannot verify the local desktop. Run setup at the computer.")
        candidates = []
        for line in listing.stdout.splitlines():
            columns = line.split()
            if len(columns) < 2 or columns[1] != uid or not CONNECTOR.fullmatch(columns[0]):
                continue
            check = run(
                "loginctl",
                "show-session",
                columns[0],
                "-p",
                "Active",
                "-p",
                "Class",
                "-p",
                "Remote",
                "-p",
                "User",
                "-p",
                "Type",
                "-p",
                "LockedHint",
                "-p",
                "Seat",
                "-p",
                "Desktop",
                "-p",
                "Display",
            )
            data = dict(item.split("=", 1) for item in check.stdout.splitlines() if "=" in item)
            if (
                not check.returncode
                and data.get("User") == uid
                and data.get("Class") == "user"
                and data.get("Remote") == "no"
                and data.get("Active") == "yes"
                and data.get("Type") in ("wayland", "x11")
                and data.get("Seat")
            ):
                candidates.append((columns[0], data))
        if len(candidates) != 1 or candidates[0][1].get("LockedHint") != "no":
            raise SetupError(
                "SSH setup needs one unlocked local desktop for your user. Run setup locally."
            )
        return candidates[0]

    sid, data = session()
    # The Pi login manager calls the session rpd-labwc, while labwc
    # exports labwc:wlroots. Neither a forwarded DISPLAY nor LockedHint=no
    # makes this desktop safe to share.
    if data["Type"] == "wayland" and data.get("Desktop", "").upper() in PI_LABWC and RPI_ISSUE.is_file():
        raise SetupError(PI_LABWC_HINT)

    def environment():
        reply = run("systemctl", "--user", "show-environment", "--output=json")
        values = json.loads(reply.stdout) if not reply.returncode else {}
        # i3 under SDDM can import only DISPLAY and XAUTHORITY. Match the
        # actual logind display before filling in the missing metadata.
        if (
            isinstance(values, dict)
            and data["Type"] == "x11"
            and data.get("Display")
            and data["Display"] == values.get("DISPLAY")
        ):
            values.setdefault("XDG_SESSION_TYPE", "x11")
            values.setdefault("XDG_CURRENT_DESKTOP", data.get("Desktop", ""))
        # Standalone Hyprland can omit XDG_SESSION_TYPE in its systemd import.
        if (
            isinstance(values, dict)
            and data["Type"] == "wayland"
            and data.get("Desktop")
            and data["Desktop"].lower() in str(values.get("XDG_CURRENT_DESKTOP", "")).lower().split(":")
        ):
            values.setdefault("XDG_SESSION_TYPE", "wayland")
        if (
            not isinstance(values, dict)
            or values.get("XDG_SESSION_TYPE") != data["Type"]
            or values.get("XDG_SESSION_ID", sid) != sid
            or values.get("XDG_SEAT", data["Seat"]) != data["Seat"]
        ):
            raise SetupError("The user manager and login session disagree. Run setup locally.")
        keys = ("DISPLAY", "XAUTHORITY", "XDG_CURRENT_DESKTOP", "WAYLAND_DISPLAY", "XDG_SESSION_TYPE", "HYPRLAND_INSTANCE_SIGNATURE")
        env = {k: values.get(k, "") for k in keys}
        if any(not isinstance(v, str) or "\0" in v for v in env.values()):
            raise SetupError("Invalid display environment.")
        if data["Type"] == "wayland":
            name = env["WAYLAND_DISPLAY"]
            if (
                not CONNECTOR.fullmatch(name)
                or (runtime / name).is_symlink()
                or not (runtime / name).is_socket()
                or (runtime / name).stat().st_uid != os.getuid()
            ):
                raise SetupError("The local Wayland socket is unavailable.")
        elif (data.get("Display") and data["Display"] != env["DISPLAY"]) or not re.fullmatch(
            r":[0-9]+(?:\.[0-9]+)?", env["DISPLAY"]
        ):
            raise SetupError("Expected a local X11 display.")
        return env

    env = environment()
    if not confirm(
        f"Use your local {data['Type']} desktop on {data['Seat']} (session {sid})? "
        "Approve sharing at the computer"
    ):
        raise SetupError("Desktop selection cancelled.")
    if session() != (sid, data) or environment() != env:
        raise SetupError("Local desktop changed. Try setup again.")
    for k, v in env.items():
        os.environ.pop(k, None)
        if v:
            os.environ[k] = v
    os.environ["XDG_SESSION_ID"] = sid
    os.environ["XDG_SEAT"] = data["Seat"]


def wayland_session():
    session = os.environ.get("XDG_SESSION_TYPE", "").lower()
    return session == "wayland" or (session != "x11" and bool(os.environ.get("WAYLAND_DISPLAY")))


def shadow():
    return LIB / ("portal" if wayland_session() else "x11") / "shadow"


def select_backend(desktop):
    actual = "portal" if wayland_session() else "x11"
    if desktop["BACKEND"] not in ("auto", actual):
        raise SetupError("The configured backend does not match the session. Run console-rdp setup.")
    return actual


def portal_runtime():
    value = os.environ.get("XDG_RUNTIME_DIR")
    if not value or not os.path.isabs(value):
        raise SetupError("A Wayland desktop with a private XDG_RUNTIME_DIR is required.")
    runtime = Path(value)
    private(runtime, True)
    return runtime


def wait_for_desktop(timeout=20):
    """The graphical target can start before the compositor imports its environment."""
    deadline = time.monotonic() + timeout
    wayland = wayland_session()
    keys = ("XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP", "WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE")
    while True:
        if wayland:
            name = os.environ.get("WAYLAND_DISPLAY")
            if name and os.environ.get("XDG_CURRENT_DESKTOP") and (portal_runtime() / name).is_socket():
                return
        elif os.environ.get("XDG_SESSION_TYPE", "").lower() == "x11" or os.environ.get("DISPLAY"):
            return

        left = deadline - time.monotonic()
        if left <= 0:
            raise SetupError("Timed out waiting for the graphical session. The service will retry.")
        time.sleep(min(left, 0.2))
        # A unit's environment is a snapshot. In particular WAYLAND_DISPLAY
        # may only become available in the manager after GNOME Shell starts.
        # Never scan runtime sockets, import unrelated variables, or drop a
        # known Wayland session back to Xwayland.
        try:
            result = run("systemctl", "--user", "show-environment", "--output=json", timeout=1)
            current = json.loads(result.stdout) if not result.returncode else {}
        except (OSError, ValueError, subprocess.TimeoutExpired):
            continue
        if not isinstance(current, dict) or (wayland and current.get("XDG_SESSION_TYPE") == "x11"):
            continue
        for key in keys:
            value = current.get(key)
            if isinstance(value, str) and value and "\0" not in value:
                os.environ[key] = value
        wayland = wayland or wayland_session()


def portal_display():
    name = os.environ.get("WAYLAND_DISPLAY")
    if not name or not (portal_runtime() / name).is_socket():
        raise SetupError("Open a terminal inside the Wayland desktop and try again.")
    desktop = os.environ.get("XDG_CURRENT_DESKTOP", "")
    desktops = set(desktop.upper().split(":"))
    if desktops.intersection(PI_LABWC) and RPI_ISSUE.is_file():
        raise SetupError(PI_LABWC_HINT)
    if "HYPRLAND" in desktops:
        return "Hyprland"
    if not desktops.intersection({"GNOME", "KDE"}):
        raise SetupError(
            "Wayland control supports KDE Plasma, GNOME and Hyprland. "
            "This compositor has not passed the input and lock checks."
        )
    return "KDE Plasma" if "KDE" in desktops else "GNOME"


def portal_property(interface, key):
    """Read only portal properties. Neither doctor nor setup probes request a session."""
    try:
        result = run(
            "busctl",
            "--user",
            "--timeout=4s",
            "get-property",
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            f"org.freedesktop.portal.{interface}",
            key,
            timeout=5,
        )
    except (OSError, subprocess.TimeoutExpired):
        return 0
    match = re.fullmatch(r"u ([0-9]+)", result.stdout.strip())
    return int(match[1]) if result.returncode == 0 and match else 0


def portal_monitors():
    result = run(shadow(), "/portal-monitors")
    choices = {}
    for line in result.stdout.splitlines():
        name, _, dimensions = line.partition("\t")
        if CONNECTOR.fullmatch(name) and re.fullmatch(r"[0-9]+x[0-9]+", dimensions):
            if name in choices:
                raise SetupError("Duplicate output names. Check your display configuration.")
            choices[name] = f"{name}   {dimensions} logical pixels"
    if result.returncode or not choices:
        raise SetupError("Cannot list Wayland outputs. Check the desktop session and WAYLAND_DISPLAY.")
    return choices


def portal_status():
    """Return only known diagnostic fields. Restore tokens never belong in status output."""
    result = {}
    try:
        path = portal_runtime() / "console-rdp-portal.status"
        private(path)
        for line in path.read_text().splitlines():
            key, _, value = line.partition("=")
            if key in (
                "state",
                "monitor",
                "width",
                "height",
                "logical_width",
                "logical_height",
                "input",
                "clipboard",
                "touch",
            ) and CONNECTOR.fullmatch(value):
                result[key] = value
    except (OSError, ValueError, SetupError):
        pass
    return result


def hyprland_grant(desktop, sharing, *, temporary=False):
    # ScreenCast alone never authorizes virtual input or the data-control protocol.
    name = desktop["CONNECTOR"]
    if name == "auto" or not CONNECTOR.fullmatch(name):
        raise SetupError("Select a physical output before granting access.")
    if not shutil.which("zenity"):
        raise SetupError("Install zenity to grant keyboard and pointer access on the local desktop.")

    def authorize(text):
        response = subprocess.run(
            [
                "zenity",
                "--question",
                "--default-cancel",
                "--no-markup",
                "--title=Console RDP - Hyprland",
                "--ok-label=Allow",
                "--cancel-label=Deny",
                "--text=" + text,
            ],
            stdin=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL if temporary else None,
            timeout=120,
            env=dict(os.environ, LC_ALL="C.UTF-8", GDK_BACKEND="wayland"),
        )
        if response.returncode not in (0, 1):
            raise SetupError(
                f"Could not display the local approval dialog (zenity {response.returncode})."
            )
        return response.returncode == 0

    print("Approve virtual input locally in Hyprland. Screen sharing will ask separately.", flush=True)
    if not authorize(
        f"Allow Console RDP clients to control this desktop while sharing {name}?\n\n"
        "Virtual keyboard and mouse access affects the whole desktop. "
        + ("Access ends when the web share stops." if temporary else
           "This choice is saved until you revoke it with console-rdp reauthorize.")
    ):
        raise SetupError("Local keyboard and pointer access declined.")
    clip = sharing["CLIPBOARD"] != "0" and authorize(
        "Also allow authenticated clients to read and replace clipboard text while connected? "
        + ("Access ends when the web share stops." if temporary else
           "This permission is saved separately from screen sharing.")
    )
    return f"{name}\n{int(clip)}\n".encode()


def portal_environment(desktop, sharing):
    platform_name = portal_display()
    directory = CONFIG / "wayland"
    directory.mkdir(mode=0o700, exist_ok=True)
    private(directory, True)
    status = portal_runtime() / "console-rdp-portal.status"
    if status.is_symlink() or status.exists():
        private(status)
        status.unlink()
    env = {
        FEATURE + "PORTAL_STATE": str(directory),
        FEATURE + "PORTAL_MONITOR": desktop["CONNECTOR"],
        FEATURE + "PORTAL_STATUS": str(status),
    }
    if platform_name == "Hyprland":
        grant = directory / "hyprland.approval"
        if not grant.exists():
            raise SetupError("Open console-rdp setup to grant Hyprland input access locally.")
        private(grant)
        fields = grant.read_text().splitlines()
        if len(fields) != 2 or fields[0] != desktop["CONNECTOR"] or fields[1] not in ("0", "1"):
            raise SetupError("Hyprland approval does not match the selected output. Run setup again.")
        env[FEATURE + "HYPRLAND_INPUT"] = "1"
        if fields[1] == "1" and sharing["CLIPBOARD"] != "0":
            env[FEATURE + "HYPRLAND_CLIPBOARD"] = "1"
            env[FEATURE + "CLIPBOARD"] = "1"
        else:
            env[FEATURE + "CLIPBOARD"] = "0"
        return env
    if desktop["PEN"] == "1" and sharing["TOUCH"] == "1" and os.access("/dev/uinput", os.W_OK):
        env[FEATURE + "PEN"] = "1"
    return env


def configure_portal(desktop, sharing):
    effective = desktop.copy()
    if not wayland_session():
        return effective
    platform_name = portal_display()
    choices = portal_monitors()
    current = effective["CONNECTOR"]
    if len(choices) == 1:
        target = next(iter(choices))
        print(f"Wayland output   {choices[target]}")
    else:
        index = list(choices).index(current) if current in choices else 0
        target = list(choices)[menu("Choose the Wayland output to share", list(choices.values()), index)]
    effective["CONNECTOR"] = target
    print(f"Approve screen and input access in {platform_name}. Select only {target} if asked.")
    if platform_name == "GNOME":
        print("Turn on Allow Remote Interaction. Use Remember This Selection to reuse the approval.")
        if sharing["CLIPBOARD"] != "0":
            print("For copy and paste, also turn on Allow Clipboard Access if offered.")
    print("The session stays authorized between connections. Older portals may ask again at login.")
    effective["PEN"] = "0"
    if platform_name == "Hyprland":
        print(
            "Hyprland supports virtual keyboard and pointer, with optional text clipboard. "
            "Touch and pen are unavailable."
        )
        return effective
    if sharing["TOUCH"] == "1":
        if len(choices) == 1 and os.access("/dev/uinput", os.W_OK):
            print("The optional pen uses a virtual Linux input device outside the desktop portal.")
            effective["PEN"] = (
                "1" if confirm("Allow pen input via uinput?", desktop["PEN"] == "1") else "0"
            )
        else:
            print(
                "Touch uses the desktop portal. Pen needs one monitor and write access to /dev/uinput."
            )
    return effective


def x11_depth():
    display = os.environ.get("DISPLAY")
    if not display or wayland_session():
        return None
    try:
        x = ctypes.CDLL("libX11.so.6")
    except OSError:
        return None
    x.XOpenDisplay.restype = ctypes.c_void_p
    dpy = ctypes.c_void_p(x.XOpenDisplay(None))
    if not dpy.value:
        return None
    try:
        return x.XDefaultDepth(dpy, x.XDefaultScreen(dpy))
    finally:
        x.XCloseDisplay(dpy)


def monitors():
    listed = run(shadow(), "/subsystem:X11", "/monitors")
    screens = {}
    for row in (listed.stdout + "\n" + listed.stderr).splitlines():
        match = re.search(r"(\*?)\s*\[(\d+)\]\s+(\d+x\d+)\s+(\+-?\d+\+-?\d+)", row)
        if match:
            primary, index, size, location = match.groups()
            screens[index] = f"Monitor {index}   {size}   {location}" + ("   primary" if primary else "")
    if not screens:
        raise SetupError("Could not enumerate X11 monitors. Check DISPLAY and XAUTHORITY.")
    return screens


DESKTOP = {
    "CLIPBOARD": "0",
    "DRIVES": "0",
    "DRIVE_LINK": "0",
    "AUDIO": "0",
    "MICROPHONE": "0",
    "CAMERA": "0",
    "CAMERA_DEVICE": "all",
    "CAMERA_SIZE": "1920x1080",
    "TOUCH": "0",
    "CURSOR": "1",
}
IPAD = dict(
    DESKTOP,
    CLIPBOARD="rich",
    DRIVES="rw",
    DRIVE_LINK="1",
    AUDIO="1",
    MICROPHONE="1",
    CAMERA="pipewire",
    TOUCH="1",
)
PERFORMANCE = {
    "ADAPTIVE": "1",
    "QUALITY": "auto",
    "FPS": "30",
    "MAX_FPS": "60",
    "KBPS": "100000",
    "CONTROL": "1",
    "UDP": "1",
    "HWACCEL": "auto",
    "AVC444": "0",
    "EXPERIMENTAL_CODEC": "off",
}
EXPERIMENTAL_CODECS = ("off", "auto", "hevc", "av1")


def custom_sharing(old):
    settings = DESKTOP | old
    for key, label, values, captions in [
        (
            "CLIPBOARD",
            "Clipboard",
            ("0", "1", "rich"),
            ["Off", "Text", "Rich text and images"],
        ),
        (
            "DRIVES",
            "Redirected drives",
            ("0", "1", "rw"),
            ["Off", "Read only", "Read/write (can delete client files)"],
        ),
    ]:
        settings[key] = values[menu(label, captions, values.index(settings[key]))]
    settings["DRIVE_LINK"] = str(
        int(settings["DRIVES"] != "0" and confirm("Create ~/RDP-Drives for connected drives?", True))
    )
    for key, prompt, on in [
        ("AUDIO", "Send desktop audio to the client?", "1"),
        ("MICROPHONE", "Offer the client microphone on demand?", "1"),
        ("CAMERA", "Offer client cameras on demand via PipeWire?", "pipewire"),
        (
            "TOUCH",
            "Request touch through the desktop portal?"
            if wayland_session()
            else "Enable touch and pen input via uinput?",
            "1",
        ),
        ("CURSOR", "Draw the desktop cursor in the stream?", "1"),
    ]:
        settings[key] = on if confirm(prompt, settings[key] == on) else "0"
    return settings


def choose_features(old, perf):
    labels = [
        "Desktop — screen, keyboard and pointer",
        "Full iPad — rich clipboard, read/write drives, audio, microphone, cameras, touch and pen",
        "Custom — choose each feature",
    ]
    if wayland_session():
        labels[1] = (
            "Full iPad — supported clipboard, read/write drives, audio, microphone, cameras and touch"
        )
    if old:
        labels.insert(0, "Keep current sharing options")
    mode = menu("Sharing preset", labels) - bool(old)
    if mode < 0:
        settings = old.copy()
    elif mode == 2:
        settings = custom_sharing(old)
    else:
        settings = (IPAD if mode == 1 else DESKTOP).copy()
    if settings["DRIVES"] == "rw":
        print("Read/write access allows Linux apps to modify or delete files on redirected drives.")
    if not wayland_session() and settings["TOUCH"] == "1" and not os.access("/dev/uinput", os.W_OK):
        print("Touch and pen need access to /dev/uinput. Keyboard and pointer remain available.")
    grid = old.get("ASPECT", "2752x1976" if mode == 1 else "")
    if mode >= 0 or confirm("Change the display fit?"):
        fit = menu(
            "Display fit (keeps the local monitor resolution)",
            [
                "Native",
                "iPad 2752 × 1976 with pointer correction",
                "Another tablet size",
            ],
            1 if grid == "2752x1976" else (2 if grid else 0),
        )
        if fit == 2:
            while True:
                dimensions = input(f"Client size in landscape, e.g. 2360x1640 [{grid}] ").strip() or grid
                if valid_grid(dimensions):
                    grid = dimensions
                    break
                print("Use WIDTHxHEIGHT between 320 and 8192 pixels per side.")
        else:
            grid = "2752x1976" if fit else ""
        settings["INPUT"] = settings["ASPECT"] = grid
    settings["LOCATION"] = str(
        int(confirm("Allow on-demand client location requests?", old.get("LOCATION") == "1"))
    )
    geo = (
        not NIX_PACKAGE
        and settings["LOCATION"] == "1"
        and confirm(
            "Install the system GeoClue bridge for authorized apps (requires sudo)?",
            owns_geo(),
        )
    )
    tuning = PERFORMANCE | perf
    tuning["UDP"] = str(
        int(confirm("Try reliable UDP when supported (TCP fallback)?", tuning["UDP"] == "1"))
    )
    tuning["HWACCEL"] = (
        "auto"
        if confirm(
            "Use VAAPI hardware acceleration when available (including AMD)?",
            tuning["HWACCEL"] == "auto",
        )
        else "0"
    )
    tuning["EXPERIMENTAL_CODEC"] = EXPERIMENTAL_CODECS[
        menu(
            "Experimental video codecs for compatible clients",
            ["Off (recommended)", "Automatic", "HEVC", "AV1"],
            EXPERIMENTAL_CODECS.index(tuning["EXPERIMENTAL_CODEC"]),
        )
    ]
    return settings, tuning, geo


def valid_grid(value):
    return bool(
        re.fullmatch(r"[0-9]{3,4}x[0-9]{3,4}", value)
        and all(320 <= int(part) <= 8192 for part in value.split("x"))
    )


def private(path, directory=False):
    info = path.lstat()
    correct_type = stat.S_ISDIR if directory else stat.S_ISREG
    if (
        not correct_type(info.st_mode)
        or info.st_uid != os.getuid()
        or info.st_mode & 0o077
        or not directory
        and (info.st_size == 0 or info.st_size > 65536 or info.st_nlink != 1)
    ):
        raise SetupError(f"{path} must be private to your desktop user and cannot be a symlink.")


def write_private(path, data):
    if path.exists() or path.is_symlink():
        private(path)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as output:
        try:
            output.write(data)
            output.flush()
            os.replace(output.name, path)
        finally:
            Path(output.name).unlink(missing_ok=True)


def read_config(name, allowed, prefix="", *, defaults=None):
    file = CONFIG / name
    private(file)
    settings = {}
    for line in file.read_text().splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        key, equals, value = line.partition("=")
        option = key.removeprefix(prefix)
        if not equals or not key.startswith(prefix) or option not in allowed or option in settings:
            raise SetupError(f"Unknown or duplicate option in {file}.")
        settings[option] = value
    settings = (defaults or {}) | settings
    if missing := allowed - settings.keys():
        raise SetupError(f"Missing {', '.join(sorted(missing))} in {file}.")
    return settings


def save_config(name, values, prefix=""):
    text = "# Managed by console-rdp setup. Plain KEY=value lines only.\n"
    text += "".join(f"{prefix}{key}={value}\n" for key, value in values.items())
    write_private(CONFIG / name, text.encode())


def configuration():
    private(CONFIG, True)
    network = read_config("network.conf", {"ADDRESS", "INTERFACE", "PORT", "MONITOR"})
    sharing = read_config("sharing.conf", set(DESKTOP) | {"LOCATION", "ASPECT", "INPUT"}, FEATURE)
    # A 0.1.0 desktop can restart on upgrade without rewriting its files.
    perf = read_config(
        "performance.conf", set(PERFORMANCE), FEATURE, defaults={"EXPERIMENTAL_CODEC": "off"}
    )
    if not re.fullmatch(r"[\w.:-]{1,15}", network["INTERFACE"], re.ASCII):
        raise SetupError("Invalid interface name.")
    if network["ADDRESS"] not in ("auto4", "auto6"):
        ipaddress.ip_address(network["ADDRESS"])
    for key, value, low, high in [
        ("PORT", network["PORT"], 1024, 65535),
        ("MONITOR", network["MONITOR"], 0, 15),
        ("FPS", perf["FPS"], 1, 60),
        ("MAX_FPS", perf["MAX_FPS"], 1, 60),
        ("KBPS", perf["KBPS"], 500, (2**32 - 1) // 1000),
    ]:
        if (
            not value.isascii()
            or not value.isdecimal()
            or not low <= int(value) <= high
            or str(int(value)) != value
        ):
            raise SetupError(f"Invalid {key}, expected {low} to {high}.")
    if int(perf["FPS"]) > int(perf["MAX_FPS"]):
        raise SetupError("FPS cannot exceed MAX_FPS.")
    allowed = {
        "CLIPBOARD": ("0", "1", "rich"),
        "DRIVES": ("0", "1", "rw"),
        "CAMERA": ("0", "pipewire"),
        "CAMERA_DEVICE": ("all", "front", "rear"),
        "CAMERA_SIZE": ("1280x720", "1920x1080"),
        "QUALITY": ("auto", "responsive", "sharp"),
        "HWACCEL": ("0", "auto"),
        "EXPERIMENTAL_CODEC": EXPERIMENTAL_CODECS,
    }
    for key, value in (sharing | perf).items():
        if key in ("FPS", "MAX_FPS", "KBPS"):
            continue
        if key in ("ASPECT", "INPUT"):
            if value and not valid_grid(value):
                raise SetupError(f"Invalid {key} dimensions.")
        elif value not in allowed.get(key, ("0", "1")):
            raise SetupError(f"Invalid value for {key}.")
    return network, sharing, perf


def username():
    if not SAM.exists() and not SAM.is_symlink():
        user = pwd.getpwuid(os.getuid()).pw_name
        if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", user):
            user = "console"
        return user
    private(SAM)
    match = re.fullmatch(rb"([A-Za-z0-9._-]{1,64}):::[a-fA-F0-9]{32}:::\n?", SAM.read_bytes())
    if not match:
        raise SetupError(f"Unsupported credential file {SAM}. Keep a backup before replacing it.")
    return match[1].decode()


def sam_record(user, password):
    if len(password) < 8 or len(password) >= 1024 or any(ch in password for ch in (b"\n", b"\r", b"\0")):
        raise SetupError("Use a separate password of 8 to 1023 bytes.")
    winpr = ctypes.CDLL(str(shadow().parent / "lib/libconsole-rdp-winpr3.so.3"))
    digest = ctypes.create_string_buffer(16)
    if not winpr.winpr_InitializeSSL(0) or not winpr.NTOWFv1A(password, len(password), digest):
        raise SetupError("WinPR could not create the RDP credential.")
    return f"{user}:::{digest.raw.hex()}:::\n".encode()


def new_password(user):
    print(f"Set a separate Console RDP password for {user}. Use at least 8 bytes.")
    with warnings.catch_warnings():
        warnings.simplefilter("error", getpass.GetPassWarning)
        while True:
            password = getpass.getpass("New RDP password: ")
            if password != getpass.getpass("Confirm password: "):
                print("Passwords did not match. Try again.")
            elif not 8 <= len(password.encode()) < 1024:
                print("Use a password of 8 to 1023 bytes.")
            else:
                write_private(SAM, sam_record(user, password.encode()))
                return


def certificate(address):
    """Generate both or neither, preserving the client trust decision on upgrades."""
    if not any(p.exists() or p.is_symlink() for p in (CERT, KEY)):
        with tempfile.TemporaryDirectory(dir=TLS) as tmp:
            key, cert = Path(tmp) / "key", Path(tmp) / "cert"
            result = run(
                "openssl",
                "req",
                "-new",
                "-x509",
                "-newkey",
                "rsa:3072",
                "-sha256",
                "-nodes",
                "-days",
                "1825",
                "-subj",
                "/CN=Console RDP",
                "-addext",
                f"subjectAltName=IP:{address.ip}",
                "-addext",
                "basicConstraints=critical,CA:FALSE",
                "-addext",
                "keyUsage=critical,digitalSignature,keyEncipherment",
                "-addext",
                "extendedKeyUsage=serverAuth",
                "-keyout",
                key,
                "-out",
                cert,
                timeout=60,
            )
            if result.returncode:
                raise SetupError("Could not create a TLS certificate with OpenSSL.")
            key.replace(KEY)
            cert.replace(CERT)
    return fingerprint()


def fingerprint():
    for p in (TLS.parent, TLS):
        private(p, True)
    for p in (KEY, CERT):
        private(p)
    pub = run("openssl", "pkey", "-in", KEY, "-pubout")
    pem = run("openssl", "x509", "-in", CERT, "-pubkey", "-noout")
    fp = run("openssl", "x509", "-in", CERT, "-fingerprint", "-sha256", "-noout")
    if (
        pub.returncode
        or pem.returncode
        or fp.returncode
        or pub.stdout != pem.stdout
        or run("openssl", "x509", "-in", CERT, "-noout", "-checkend", "0").returncode
    ):
        raise SetupError(f"Missing, mismatched or expired TLS certificate pair in {TLS}.")
    return fp.stdout.strip().partition("=")[2]


def recover_drive_mount(runtime, name="rdp-drives"):
    """Detach only a verified, disconnected mount left by a killed Shadow."""
    if not runtime or not os.path.isabs(runtime):
        return
    base = Path(runtime)
    link = base / name
    try:
        private(base, True)
        info = link.lstat()
        if not stat.S_ISLNK(info.st_mode) or info.st_uid != os.getuid():
            return
        target = link.readlink()
        if target.parent != base or not re.fullmatch(r"rdp-drives-[a-zA-Z0-9]{6}", target.name):
            return
        # Check the actual filesystem, source and UID before touching the target.
        # Reject stacked mounts and bind mounts of a subdirectory.
        entries = []
        for line in Path("/proc/self/mountinfo").read_bytes().splitlines():
            left, sep, right = line.partition(b" - ")
            fields = left.split()
            if sep and len(fields) >= 6 and fields[4] == os.fsencode(target):
                entries.append((fields[3], right.split()))
        if len(entries) != 1:
            return
        root, mount = entries[0]
        if root != b"/" or len(mount) != 3 or mount[:2] != [b"fuse", b"rdp-drives"]:
            return
        if f"user_id={os.getuid()}".encode() not in mount[2].split(b","):
            return
        # A cached getattr can still succeed immediately after Shadow dies.
        # Open the directory itself without following a replacement symlink.
        try:
            fd = os.open(target, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        except OSError as error:
            if error.errno != errno.ENOTCONN:
                return
        else:
            os.close(fd)
            return  # A live mount is never ours to detach.
        if not os.path.samestat(info, link.lstat()):
            return
        # A file manager may still hold the disconnected mount open. Detach
        # it lazily. Shadow reclaims the empty directory and replaces its own
        # shortcut on the next connection.
        if run("fusermount3", "-uz", target, timeout=3).returncode:
            print("Could not unmount the disconnected Console RDP drive.", file=sys.stderr)
    except FileNotFoundError:
        return
    except (OSError, SetupError, subprocess.TimeoutExpired) as error:
        print(f"Skipped Console RDP drive cleanup ({error}).", file=sys.stderr)


def recover_drives():
    # The shortcut preference can change between a crash and the next start.
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    for name in ("rdp-drives", ".rdp-drive-mount"):
        recover_drive_mount(runtime, name)


DYNAMIC = "dynamic.conf"


def dynamic_endpoint(network, choices, bind="auto", interface="auto"):
    primary = resolve(network, choices)
    if bind == "auto":
        address, port = primary, int(network["PORT"]) + 1
    else:
        match = re.fullmatch(r"(?:\[([0-9a-fA-F:]+)\]|([0-9.]+)):([0-9]{1,5})", bind)
        if not match:
            raise SetupError("Expected IPv4:port or [IPv6]:port.")
        ip = ipaddress.ip_address(match[1] or match[2])
        if ip.version != (6 if match[1] else 4):
            raise SetupError("Use brackets only for IPv6.")
        candidates = [a for a in choices if a.ip == str(ip) and interface in ("auto", a.interface)]
        if len(candidates) != 1 or ip.is_unspecified or ip.is_multicast:
            raise SetupError("Select an unambiguous local unicast address.")
        address, port = candidates[0], int(match[3])
    if not 1024 <= port <= 65535:
        raise SetupError("Choose an explicit IP:port with a port between 1024 and 65535.")
    if address.ip == primary.ip and port == int(network["PORT"]):
        raise SetupError("The fixed and dynamic endpoints must differ.")
    return address, port


def dynamic_saved(network):
    path = CONFIG / DYNAMIC
    if not path.exists() and not path.is_symlink():
        return None
    settings = read_config(DYNAMIC, {"BIND", "INTERFACE"})
    address, port = dynamic_endpoint(network, addresses(), settings["BIND"], settings["INTERFACE"])
    return f"{address.ip} {port} {address.interface}"


def dynamic_request(command):
    import socket
    runtime = portal_runtime()
    server = runtime / "console-rdp-dynamic.sock"
    info = server.lstat()
    if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise SetupError("Refusing an unsafe local management socket.")
    with tempfile.TemporaryDirectory(dir=runtime) as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        sock.settimeout(190 if command.startswith("yes ") else 16)
        sock.bind(str(Path(tmp) / "reply"))
        sock.connect(str(server))
        sock.send(command.encode("ascii"))
        result = json.loads(sock.recv(2048))
        if "error" in result:
            raise SetupError(result["error"])
        return result


def dynamic_manager(operation, bind=None):
    if operation == "recover":
        # ExecStopPost also runs after SIGKILL, even without a usable display.
        recover_drives()
    desktop = desktop_config()
    connector = desktop["CONNECTOR"]
    path = CONFIG / DYNAMIC
    helper = LIB / "dynamic/desktop.py"
    if operation == "recover":
        if wayland_session():
            if (portal_runtime() / "console-rdp-windows/layout.json").exists():
                execute(str(helper), "recover", connector)
        elif (os.environ.get("DISPLAY") and (portal_runtime() / "console-rdp-x11.layout").exists()
              and shadow().is_file()):
            execute(str(shadow()), "/dynamic-recover")
        return
    private(CONFIG, True)
    try:
        previous = dynamic_request("status")
    except (FileNotFoundError, ConnectionRefusedError):
        if operation == "yes":
            raise SetupError("Start the Console RDP desktop service before enabling dynamic mode.") from None
        previous = {"listening": False, "binding": "", "reason": "service_offline"}
    result = previous
    if operation == "yes":
        network = read_config("network.conf", {"ADDRESS", "INTERFACE", "PORT", "MONITOR"})
        address, port = dynamic_endpoint(network, addresses(), bind or "auto")
        if address.kind == "public address":
            print("Warning: the dynamic RDP listener will use a public address.", file=sys.stderr)
        endpoint = f"{address.ip} {port} {address.interface}"
        same = (previous["listening"] and previous.get("binding") == endpoint
                and previous.get("reason") in ("none", "aligned", "unsupported_size"))
        if not same and select_backend(desktop) == "portal":
            if connector == "auto":
                raise SetupError("Select a specific display in console-rdp setup first.")
            print(f"Approve window management for {connector} on the local desktop.", file=sys.stderr)
            if "HYPRLAND" in os.getenv("XDG_CURRENT_DESKTOP", "").upper():
                print("In the additional screen picker, choose the temporary CRDP-… output "
                      "and remember the selection.", file=sys.stderr)
            else:
                print("If prompted, choose the virtual display, allow remote control and "
                      "remember the selection.", file=sys.stderr)
            execute(str(helper), "approve", connector)
        settings = {"BIND": f"{address.host}:{port}" if bind else "auto",
                    "INTERFACE": address.interface if bind else "auto"}
        if not same:
            result = dynamic_request("yes " + endpoint)
        try:
            save_config(DYNAMIC, settings)
        except (OSError, SetupError):
            if not same:
                dynamic_request("yes " + previous["binding"] if previous["listening"] else "no")
            raise
    elif operation == "no":
        if previous.get("reason") != "service_offline":
            result = dynamic_request("no")
        path.unlink(missing_ok=True)
        deadline = time.monotonic() + 15
        while (result.get("pending") or result.get("exact") or result.get("grace")
               or result.get("reason") == "aligned"):
            if time.monotonic() > deadline:
                raise SetupError("Listener closed. Still waiting for the desktop to restore.")
            time.sleep(.1)
            result = dynamic_request("status")
        if result.get("restore_failed"):
            raise SetupError("Listener closed. Check the recovery journal before changing the desktop.")
        if wayland_session() and (CONFIG / "wayland/dynamic.approval").exists():
            execute(str(helper), "disable", connector)
    result["enabled"] = path.exists()
    if result["binding"]:
        ip, port, interface = result["binding"].split()
        result["endpoint"] = f"{Address(interface, ip).host}:{port}"
    return result


def dynamic_cli(argv):
    parser = argparse.ArgumentParser(prog="rdpctl dynamic")
    parser.add_argument("operation", choices=("yes", "no", "status", "recover"))
    parser.add_argument("bind", nargs="?")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    if args.bind and args.operation != "yes":
        parser.error("Only dynamic yes accepts an address.")
    os.umask(0o077)
    os.environ["PATH"] = SYSTEM_PATH
    try:
        if os.getenv("SSH_CONNECTION") or os.getenv("SSH_TTY"):
            if args.operation == "yes":
                adopt_desktop()
            elif args.operation == "status":
                # SSH may lack pam_systemd. Status only needs the user's
                # management socket, validated by portal_runtime and dynamic_request.
                os.environ["XDG_RUNTIME_DIR"] = str(USER_RUNTIME)
        result = dynamic_manager(args.operation, args.bind)
        if result is None:
            return 0
        if args.json:
            print(json.dumps(result))
        else:
            print("Dynamic desktop", result.get("endpoint") or ("unavailable" if result["enabled"] else "off"))
            if result.get("pending"):
                print("Resizing desktop")
            elif result.get("reason") == "aligned":
                print(f'{result["requested_width"]}×{result["requested_height"]}  '
                      f'{result["applied_width"]}×{result["applied_height"]} desktop with edge padding  '
                      f'{result["resize_ms"]} ms')
            elif result.get("exact"):
                print(f'{result["requested_width"]}×{result["requested_height"]}  {result["resize_ms"]} ms')
            if result.get("grace"):
                print("Waiting for a reconnect")
            if result.get("reason") not in (None, "none", "aligned"):
                print(result["reason"].replace("_", " "))
            print("Configuration", CONFIG / DYNAMIC)
        return 0
    except EOFError:
        print("rdpctl: SSH setup needs interactive confirmation. Run from your desktop terminal.", file=sys.stderr)
        return 1
    except (OSError, ValueError, SetupError, subprocess.SubprocessError) as exc:
        print(f"rdpctl: {exc}", file=sys.stderr)
        return 1


def serve():
    desktop = desktop_config()
    backend = select_backend(desktop)
    network, sharing, perf = configuration()
    private(SAM)
    username()
    fingerprint()
    address = resolve(network, addresses())
    env = {k: v for k, v in os.environ.items() if not k.startswith(FEATURE)}
    env.update({FEATURE + k: v for k, v in (sharing | perf).items() if v and v != "0"})
    if sharing["DRIVES"] != "0":
        recover_drives()
        if sharing["DRIVE_LINK"] != "1":
            env[FEATURE + "DRIVE_LINK"] = "recovery"
    env[FEATURE + "PREDICTIVE_FILE"] = str(CONFIG / "predictive.conf")
    env["FREERDP_SHADOW_INTERFACE"] = address.interface
    env[FEATURE + "DYNAMIC_CONTROL"] = "1"
    if os.environ.get(FEATURE + "ROTATION_TRACE") == "1":
        env[FEATURE + "ROTATION_TRACE"] = "1"
    env[FEATURE + "DYNAMIC_HELPER"] = str(LIB / "dynamic/desktop.py")
    try:
        dynamic = dynamic_saved(network)
        if dynamic:
            env[FEATURE + "DYNAMIC_BIND"] = dynamic
    except (OSError, ValueError, SetupError) as exc:
        print(f"console-rdp: dynamic listener unavailable: {exc}", file=sys.stderr)
    env["XDG_CONFIG_HOME"] = str(CONFIG)
    if backend == "portal":
        try:
            env.update(portal_environment(desktop, sharing))
        except SetupError as exc:
            print(f"console-rdp: {exc}", file=sys.stderr)
            return 77
        if env.get(FEATURE + "HYPRLAND_INPUT"):
            env.pop(FEATURE + "TOUCH", None)
            if env.get(FEATURE + "CLIPBOARD") == "0":
                env.pop(FEATURE + "CLIPBOARD")
    command = [
        "stdbuf",
        "-oL",
        str(shadow()),
        f"/bind-address:{address.host}",
        f"/port:{network['PORT']}",
        *(
            ["/subsystem:portal"]
            if backend == "portal"
            else ["/subsystem:X11", f"/monitors:{network['MONITOR']}"]
        ),
        "/sec:nla",
        "+auth",
        f"/sam-file:{SAM}",
        "+may-view",
        "+may-interact",
        "/max-connections:1",
        "/log-level:INFO",
    ]
    # A listener bound to a disappearing interface may otherwise survive a
    # DHCP renewal while becoming unreachable. Ask systemd to retry only
    # when our selected endpoint changes. A peer roaming to 5G is unaffected.
    process = subprocess.Popen(command, env=env)
    try:
        while True:
            try:
                code = process.wait(timeout=10)
                if code == 77:
                    if env.get(FEATURE + "HYPRLAND_INPUT"):
                        (CONFIG / "wayland/hyprland.approval").unlink(missing_ok=True)
                    return 77
                if code:
                    raise SetupError(f"Shadow exited with status {code}.")
                return
            except subprocess.TimeoutExpired:
                if resolve(network, addresses()) != address:
                    raise SetupError("Selected network address changed, rebinding.")
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=16)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def owns_geo():
    return GEO_UNIT.is_file() and f"\nUser={os.getuid()}\n" in GEO_UNIT.read_text()


def geoclue(enable):
    if enable != owns_geo():
        execute(
            "sudo",
            "/usr/bin/python3",
            "-I",
            LIB / "geoclue.py",
            "enable" if enable else "disable",
            str(os.getuid()),
        )


def shortcut(enabled):
    target = Path(f"/run/user/{os.getuid()}/rdp-drives")
    if DRIVES.is_symlink() and DRIVES.readlink() == target:
        if not enabled:
            DRIVES.unlink()
    elif enabled:
        if DRIVES.is_symlink() or DRIVES.exists():
            print(f"Existing {DRIVES} unchanged. Connected drives are under {target}.")
        else:
            DRIVES.symlink_to(target)


def property_value(name, unit=UNIT):
    return run("systemctl", "--user", "show", "--value", "-p", name, unit).stdout.strip()


def service_pids():
    pid = property_value("MainPID")
    if not pid.isdecimal() or pid == "0":
        return []
    try:
        children = Path(f"/proc/{pid}/task/{pid}/children").read_text().split()
    except FileNotFoundError:
        children = []
    return [pid, *children]


def active_peer():
    pids = service_pids()
    if not pids:
        return False
    result = run("ss", "-Hntp", "state", "established")
    if result.returncode:
        raise SetupError("Cannot check for connected clients.")
    return any(f"pid={pid}," in result.stdout for pid in pids)


def listener(address, port):
    result = run("ss", "-Hnltp", f"sport = :{port}")
    if result.returncode:
        raise SetupError("Cannot verify the listener with ss.")
    pids = service_pids()
    endpoint = f"{address.ip}%{address.interface}"
    for row in result.stdout.splitlines():
        fields = row.split()
        if len(fields) >= 5 and any(f"pid={pid}," in row for pid in pids):
            local = fields[3].rsplit(":", 1)[0].replace("[", "").replace("]", "")
            if local == endpoint:
                return True
    return False


def portal_diagnostics(record):
    try:
        name = portal_display()
        record("Wayland", "ok", name)
    except (OSError, SetupError) as error:
        record("Wayland", "blocked", str(error))
        return
    sources = portal_property("ScreenCast", "AvailableSourceTypes")
    modes = portal_property("ScreenCast", "AvailableCursorModes")
    devices = portal_property("RemoteDesktop", "AvailableDeviceTypes")
    version = portal_property("RemoteDesktop", "version")
    record(
        "ScreenCast",
        "ok" if sources & 1 and modes & 6 else "blocked",
        "monitor capture and cursor available"
        if sources & 1 and modes & 6
        else "Enable your desktop's ScreenCast portal with monitor and cursor support.",
    )
    if name == "Hyprland":
        record(
            "input",
            "ok" if shutil.which("zenity") else "install",
            "virtual keyboard and pointer require local approval and a compositor lock observer",
        )
        record("clipboard", "optional", "text with separate local approval")
        record("touch", "optional", "touch and pen unavailable on Hyprland")
    else:
        record(
            "RemoteDesktop",
            "ok" if devices & 3 == 3 else "blocked",
            f"v{version}, keyboard and pointer"
            if devices & 3 == 3
            else "Your desktop's RemoteDesktop portal must offer both keyboard and pointer.",
        )
        if version == 1:
            record(
                "approval", "optional", "This portal may ask again at every login or service restart."
            )
        record(
            "touch",
            "ok" if devices & 4 else "optional",
            "available on approval" if devices & 4 else "not offered by this portal",
        )
        clipboard = portal_property("Clipboard", "version")
        record(
            "clipboard",
            "ok" if clipboard else "optional",
            f"portal v{clipboard}" if clipboard else "not offered by this portal",
        )
    pipewire = (portal_runtime() / "pipewire-0").is_socket()
    record(
        "PipeWire",
        "ok" if pipewire else "blocked",
        "socket available" if pipewire else "Start the PipeWire user service.",
    )
    if status := portal_status():
        state = status.get("state")
        record(
            "portal",
            "ok" if state == "ready" else "warning",
            " ".join(f"{key}={value}" for key, value in status.items()),
        )


def reauthorize():
    name = portal_display()
    directory = CONFIG / "wayland"
    private(CONFIG, True)
    private(directory, True)
    if select_backend(desktop_config()) != "portal":
        raise SetupError("Run console-rdp setup in the Wayland desktop first.")
    if active_peer():
        raise SetupError("Disconnect RDP before resetting the Wayland approval.")
    token = (
        directory
        / {"KDE Plasma": "kde.token", "GNOME": "gnome.token", "Hyprland": "hyprland.token"}[name]
    )
    if not confirm(f"Stop Console RDP, forget the {name} approval and request access again?"):
        return
    import_display()
    execute("systemctl", "--user", "stop", UNIT)
    if token.exists() or token.is_symlink():
        private(token)
        token.unlink()
    if name == "Hyprland":
        grant = directory / "hyprland.approval"
        grant.unlink(missing_ok=True)
        write_private(grant, hyprland_grant(desktop_config(), configuration()[1]))
    execute("systemctl", "--user", "start", UNIT)
    print(f"Approve the request on the {name} desktop, then run console-rdp status.")


def wait_for_listener(address, port):
    wayland = wayland_session()
    if wayland:
        print(
            "Approve screen and input access on the local desktop if prompted. Waiting up to 120 seconds."
        )
    deadline = time.monotonic() + (120 if wayland else 6)
    while True:
        state = portal_status().get("state") if wayland else None
        if (not wayland or state == "ready") and listener(address, port):
            return True
        if state == "denied" and property_value("ExecMainStatus") == "77":
            raise SetupError(
                "Wayland access was declined or revoked. Run console-rdp reauthorize to retry."
            )
        if state == "failed" and property_value("SubState") in ("failed", "auto-restart"):
            break
        if time.monotonic() >= deadline:
            if state in ("locked", "authorizing") and property_value("ActiveState") == "active":
                print("Settings saved. Waiting for local unlock or desktop approval.")
                print("Run console-rdp status and wait for state=ready before connecting.")
                return False
            break
        time.sleep(0.2)
    raise SetupError(
        f"Could not verify the listener. Check journalctl --user -u {UNIT} -n 40. "
        "Check if another service uses this port, then run console-rdp setup."
    )


def doctor(repo, info, as_json=False):
    checks = {}

    def record(key, status, message):
        checks[key] = {"status": status, "detail": message}

    depth = x11_depth()
    if repo and repo.manager == "apt" and not apt_architecture_matches(platform.machine()):
        record(
            "architecture",
            "blocked",
            "Use a 64-bit OS matching the kernel. 32-bit armhf is unsupported.",
        )
    record(
        "platform",
        "ok" if repo else "blocked",
        f"{info.get('PRETTY_NAME', 'Linux')} {platform.machine()}",
    )
    if wayland_session():
        portal_diagnostics(record)
    else:
        record(
            "X11",
            "ok" if depth in (24, 30, 32) else "blocked",
            f"depth {depth}" if depth else "Open a terminal in your X11 or Wayland desktop.",
        )
    user_session = (
        shutil.which("systemctl") and not run("systemctl", "--user", "show", "-p", "Version").returncode
    )
    record(
        "systemd",
        "ok" if user_session else "blocked",
        "user manager available" if user_session else "A systemd user session is required.",
    )
    if user_session:
        graphical = not run(
            "systemctl", "--user", "is-active", "--quiet", "graphical-session.target"
        ).returncode
        if not graphical:
            login_file = DESKTOP_ENTRY.replace("/usr/bin/console-rdp", stable_command())
            configured = (
                AUTOSTART.is_file()
                and not AUTOSTART.is_symlink()
                and AUTOSTART.read_text() == login_file
            )
            record(
                "autostart",
                "ok" if configured else "optional",
                "Desktop login hook installed."
                if configured
                else "Setup will offer a desktop login hook.",
            )
    if shadow().is_file() and not backend_loads():
        record("libraries", "install", "Run console-rdp setup to install the session libraries.")
    record(
        "server",
        "ok" if shadow().is_file() else "install",
        str(shadow()) if shadow().is_file() else "console-rdp package required",
    )
    if shutil.which("ip"):
        options = addresses()
        record(
            "network",
            "ok" if options else "blocked",
            f"{len(options)} usable local addresses",
        )
    else:
        record("network", "install", "iproute tools required")
    for key, test, tip in [
        (
            "audio / camera",
            (Path(os.getenv("XDG_RUNTIME_DIR", "/nonexistent")) / "pipewire-0").is_socket(),
            "PipeWire socket",
        ),
        (
            "drives",
            shutil.which("fusermount3") and os.access("/dev/fuse", os.R_OK | os.W_OK),
            "FUSE 3",
        ),
        (
            "pen" if wayland_session() else "touch / pen",
            os.access("/dev/uinput", os.W_OK),
            "uinput access",
        ),
        (
            "hardware",
            any(os.access(node, os.R_OK | os.W_OK) for node in Path("/dev/dri").glob("renderD*")),
            "GPU render node (VAAPI support checked at runtime)",
        ),
    ]:
        record(
            key,
            "ok" if test else "optional",
            f"{tip} {'available' if test else 'unavailable'}",
        )
    if (CONFIG / "network.conf").exists() and shutil.which("ip") and shutil.which("ss"):
        try:
            network, _, _ = configuration()
            select_backend(desktop_config())
            address = resolve(network, addresses())
            record(
                "listener",
                "ok" if listener(address, network["PORT"]) else "warning",
                f"{address.interface} {address.host}:{network['PORT']}",
            )
            private(SAM)
            username()
            fingerprint()
            record("credentials", "ok", "private SAM and matching TLS certificate pair")
        except (OSError, SetupError, ValueError) as error:
            record("configuration", "warning", str(error))
    ready = all(c["status"] not in ("blocked", "warning", "install") for c in checks.values())
    if as_json:
        print(json.dumps({"ready": ready, "checks": checks}))
    else:
        for key, check in checks.items():
            print(f"[{check['status']}] {key}   {check['detail']}")
    return ready, any(c["status"] == "blocked" for c in checks.values())


def summary(address, network, sharing, perf, user, geo, desktop):
    monitor = "Wayland " + desktop["CONNECTOR"] if wayland_session() else "X11 " + network["MONITOR"]
    print(
        f"\nConsole RDP    {address.host}:{network['PORT']} on {address.interface}"
        f"\nLogin          {user} (NLA, one client at a time)"
        f"\nMonitor        {monitor}    Display fit {sharing['ASPECT'] or 'native'}"
        f"\nGraphics       {perf['QUALITY']}    {perf['FPS']}–{perf['MAX_FPS']} FPS    {perf['KBPS']} kbps"
        f"\nExperimental   {perf['EXPERIMENTAL_CODEC']}"
        f"\nTransport      {'TCP + optional UDP' if perf['UDP'] == '1' else 'TCP only'}"
        f"    VAAPI {'auto' if perf['HWACCEL'] == 'auto' else 'off'}"
    )
    extras = [
        k.lower() for k in ("AUDIO", "MICROPHONE", "CAMERA", "TOUCH", "LOCATION") if sharing[k] != "0"
    ]
    if wayland_session() and portal_display() == "Hyprland":
        extras = [item for item in extras if item != "touch"]
        sharing = sharing | {"CLIPBOARD": "1" if sharing["CLIPBOARD"] != "0" else "0"}
    if wayland_session() and desktop["PEN"] == "1":
        extras.append("pen via uinput")
    if geo:
        extras.append("GeoClue")
    print("Sharing        " + (", ".join(extras) or "screen, keyboard and pointer"))
    print(
        "Clipboard      "
        + {"rich": "rich", "1": "text", "0": "off"}[sharing["CLIPBOARD"]]
        + "    Drives "
        + {"rw": "read/write", "1": "read only", "0": "off"}[sharing["DRIVES"]]
    )


AUTOSTART = HOME / ".config/autostart/console-rdp.desktop"
DESKTOP_ENTRY = """[Desktop Entry]
Type=Application
Name=Console RDP
Exec=/usr/bin/console-rdp login
Terminal=false
NoDisplay=true
"""


def module_managed():
    return NIX_PACKAGE and NIX_MODULE.is_file()


def stable_command():
    if not NIX_PACKAGE:
        return "/usr/bin/console-rdp"
    if module_managed():
        return "/run/current-system/sw/bin/console-rdp"
    return str(NIX_PROFILE / "bin/console-rdp")


def packaged_unit(unit=UNIT):
    if not NIX_PACKAGE:
        return Path("/usr/lib/systemd/user") / unit
    if module_managed():
        return Path("/etc/systemd/user") / unit
    return NIX_PROFILE / "lib/systemd/user" / unit


def packaged_telemetry():
    fragment = property_value("FragmentPath", TELEMETRY_UNIT)
    return bool(fragment) and Path(fragment).resolve() == packaged_unit(TELEMETRY_UNIT).resolve()


def enable_nix_telemetry():
    # systemctl enable follows Nix's symlink into the current store and
    # creates a user override pinned to that generation. Link the target
    # to the stable profile or module path so upgrades take effect.
    source = packaged_unit(TELEMETRY_UNIT)
    if not NIX_PACKAGE or not source.is_file() or not packaged_telemetry():
        raise SetupError("Set up the packaged Console RDP user service first.")
    link = HOME / ".config/systemd/user/default.target.wants" / TELEMETRY_UNIT
    if link.is_symlink() and link.readlink() == source:
        return
    if link.exists() or link.is_symlink():
        raise SetupError(f"Cannot enable the packaged telemetry service. Review {link}.")
    link.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    link.symlink_to(source)


def refresh_profile_telemetry():
    # An independent Nix profile can advance even when an existing RDP
    # session stays connected. Only restart the previous profile's exporter.
    if not NIX_PACKAGE or module_managed() or not packaged_telemetry():
        return
    pid = property_value("MainPID", TELEMETRY_UNIT)
    if not pid.isdecimal() or pid == "0":
        return
    try:
        command = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
    except OSError:
        return
    if os.fsencode(LIB / "telemetry") not in command:
        execute("systemctl", "--user", "try-restart", TELEMETRY_UNIT)


def profile_links(enabled):
    if not NIX_PACKAGE or module_managed():
        return
    entry = "io.github.alfanick.ConsoleRDP.desktop"
    links = {
        HOME / ".config/systemd/user" / UNIT: packaged_unit(),
        # systemctl disable removes matching links under ~/.config/systemd.
        # Keep the unit discoverable after telemetry off for the next on.
        HOME / ".local/share/systemd/user" / TELEMETRY_UNIT: packaged_unit(TELEMETRY_UNIT),
        HOME / ".local/share/applications" / entry: NIX_PROFILE / "share/applications" / entry,
        **{
            HOME / ".local/bin" / exe: NIX_PROFILE / "bin" / exe
            for exe in ("console-rdp", "rdpctl", "rdp-location")
        },
    }
    if enabled:
        for target, source in links.items():
            ours = target.is_symlink() and target.readlink() == source
            if not source.is_file() or (not ours and (target.exists() or target.is_symlink())):
                raise SetupError(f"Cannot link {target} to {source}. Review this path.")
    for target, source in links.items():
        if target.is_symlink() and target.readlink() == source:
            if not enabled:
                target.unlink()
        elif enabled:
            target.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            target.symlink_to(source)


def session_hook(enabled):
    """Offer a login command on desktops that do not process XDG autostart."""
    desktops = os.getenv("XDG_CURRENT_DESKTOP", "").lower().split(":")
    cmd = stable_command()
    if not re.fullmatch(r"[a-zA-Z0-9_./+-]+", cmd):
        if enabled:
            print("Use the desktop's autostart preferences to run", cmd, "login")
        return
    hypr = HOME / ".config/hypr"
    entries = [
        ("i3", HOME / ".config/i3/config", f"exec --no-startup-id {cmd} login"),
        ("i3", HOME / ".i3/config", f"exec --no-startup-id {cmd} login"),
        (
            "hyprland",
            hypr / "autostart.lua",
            f'hl.on("hyprland.start", function() hl.exec_cmd("{cmd} login") end)',
        ),
        (
            "hyprland",
            hypr / "hyprland.lua",
            f'hl.on("hyprland.start", function() hl.exec_cmd("{cmd} login") end)',
        ),
        ("hyprland", hypr / "hyprland.conf", f"exec-once = {cmd} login"),
    ]
    for desktop, path, line in entries:
        if enabled and desktop not in desktops:
            continue
        if not path.is_file() or path.is_symlink() or path.stat().st_uid != os.getuid():
            continue
        text = path.read_text()
        comment = "--" if path.suffix == ".lua" else "#"
        block = f"\n{comment} Console RDP login\n{line}\n"
        if not enabled:
            if block in text:
                path.write_text(text.replace(block, ""))
            continue
        if line not in text:
            print(f"Login command   {line}")
            if confirm(f"Append this login command to {path}?", True):
                with path.open("a") as cfg:
                    cfg.write(block)
        return
    if enabled and set(desktops) & {"i3", "hyprland"}:
        print(f"Add this command to your desktop autostart configuration: {cmd} login")


def desktop_fallback(enabled):
    # Some desktops never activate graphical-session.target. Still use the
    # same service, importing the desktop environment once at graphical login.
    entry_text = DESKTOP_ENTRY.replace("/usr/bin/console-rdp", stable_command())
    if AUTOSTART.exists() or AUTOSTART.is_symlink():
        if AUTOSTART.is_symlink() or not AUTOSTART.is_file() or AUTOSTART.read_text() != entry_text:
            if enabled:
                raise SetupError(f"Cannot install desktop autostart over an existing {AUTOSTART}.")
            return
        if not enabled:
            AUTOSTART.unlink()
    elif enabled:
        AUTOSTART.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with AUTOSTART.open("x") as entry:
            entry.write(entry_text)


def import_display():
    if wayland_session():
        portal_display()
    elif not os.environ.get("DISPLAY"):
        raise SetupError("Run this command from your desktop terminal.")
    keys = [
        k
        for k in ("DISPLAY", "XAUTHORITY", "XDG_SESSION_TYPE", "WAYLAND_DISPLAY", "XDG_CURRENT_DESKTOP", "HYPRLAND_INSTANCE_SIGNATURE")
        if os.environ.get(k)
    ]
    execute("systemctl", "--user", "import-environment", *keys)


def configure():
    if wayland_session():
        portal_display()
    elif x11_depth() not in (24, 30, 32):
        raise SetupError(
            "Requires an X11 desktop at depth 24, 30 or 32, or KDE, GNOME or Hyprland on Wayland."
        )
    fragment = property_value("FragmentPath")
    if fragment and Path(fragment).resolve() != packaged_unit().resolve():
        raise SetupError(
            f"An existing unit overrides the packaged one at {fragment}. "
            "Back up and retire it before continuing."
        )
    if CONFIG.exists() or CONFIG.is_symlink():
        private(CONFIG, True)
    current, sharing, perf = {}, {}, {}
    if (CONFIG / "network.conf").exists():
        current, sharing, perf = configuration()
    desktop = desktop_config()
    previous = (current.copy(), sharing.copy(), perf.copy(), desktop.copy())
    network = choose_network(current, addresses())
    if wayland_session():
        network["MONITOR"] = current.get("MONITOR", "0")
    else:
        available = monitors()
        default = current.get("MONITOR", next((n for n, s in available.items() if "primary" in s), "0"))
        index = list(available).index(default) if default in available else 0
        network["MONITOR"] = list(available)[
            menu("Which monitor should be shared?", list(available.values()), index)
        ]
    sharing, perf, geo = choose_features(sharing, perf)
    desktop = configure_portal(desktop, sharing)
    if desktop["BACKEND"] != "auto":
        desktop["BACKEND"] = "portal" if wayland_session() else "x11"
    address = resolve(network, addresses())
    user = username()
    summary(address, network, sharing, perf, user, geo, desktop)
    print("Anyone with this RDP login who can reach the listener can control your existing desktop.")
    if not confirm("Save settings and enable automatic startup at graphical login?", True):
        raise SetupError("User configuration unchanged.")
    for directory in (CONFIG, TLS.parent, TLS):
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        private(directory, True)
    if wayland_session() and portal_display() == "Hyprland":
        directory = CONFIG / "wayland"
        directory.mkdir(mode=0o700, exist_ok=True)
        private(directory, True)
        grant = hyprland_grant(desktop, sharing)
        write_private(directory / "hyprland.approval", grant)
    if not SAM.exists():
        new_password(user)
    fp = certificate(address)
    if not NIX_PACKAGE and (geo or owns_geo()):
        try:
            geoclue(geo)
        except (OSError, subprocess.CalledProcessError):
            if not geo:
                raise
            print("GeoClue integration unavailable. Continuing with the local location command only.")
    save_config("network.conf", network)
    if wayland_session() or (CONFIG / "desktop.conf").exists():
        save_config("desktop.conf", desktop)
    save_config("sharing.conf", sharing, FEATURE)
    # Leave the default implicit so older launchers can still read this file.
    saved_perf = perf.copy()
    if saved_perf["EXPERIMENTAL_CODEC"] == "off":
        del saved_perf["EXPERIMENTAL_CODEC"]
    save_config("performance.conf", saved_perf, FEATURE)
    shortcut(sharing["DRIVE_LINK"] == "1" and sharing["DRIVES"] != "0")
    profile_links(True)
    if module_managed():
        (CONFIG / "disabled").unlink(missing_ok=True)
    execute("systemctl", "--user", "daemon-reload")
    refresh_profile_telemetry()
    if not module_managed():
        execute("systemctl", "--user", "enable", UNIT)
    graphical = run("systemctl", "--user", "is-active", "--quiet", "graphical-session.target")
    desktop_fallback(graphical.returncode != 0)
    if graphical.returncode:
        session_hook(True)
    upgraded = os.environ.pop("CONSOLE_RDP_PACKAGE_RESTART", "")
    if (
        upgraded
        and upgraded == property_value("InvocationID")
        and previous == (network, sharing, perf, desktop)
        and (
            (wayland_session() and property_value("ActiveState") == "active")
            or (not wayland_session() and listener(address, network["PORT"]))
        )
    ):
        print("The package manager already restarted your service with these settings.")
        # A legacy portal may already be asking for permission after the upgrade.
        # Leave this process in place so approval is requested only once.
        if wayland_session():
            wait_for_listener(address, network["PORT"])
    elif active_peer():
        print("Keeping your connected session. Settings take effect at next login or after")
        print(f"  systemctl --user restart {UNIT}")
    else:
        import_display()
        execute("systemctl", "--user", "restart", UNIT)
        if wait_for_listener(address, network["PORT"]):
            print(f"\nListening on {address.interface} only.")
    print(
        f"\nWindows App on iPad → Add PC → {address.host}:{network['PORT']}"
        f"\nUsername  {user}\nVerify TLS SHA-256  {fp}"
        f"\n\nYour settings\n  {CONFIG}/network.conf\n  {CONFIG}/sharing.conf\n  {CONFIG}/performance.conf"
        f"\nPrivate credentials\n  {SAM}\n  {CERT}\n  {KEY}"
        f"\nService  {packaged_unit()}"
        "\n\nconsole-rdp setup    console-rdp doctor    console-rdp password    rdpctl status"
    )
    if wayland_session():
        print(f"Wayland settings  {CONFIG}/desktop.conf")
        print(f"Private portal approvals  {CONFIG}/wayland/    Reset with console-rdp reauthorize")
    if sharing["DRIVES"] != "0":
        print(
            f"Drives  {DRIVES if sharing['DRIVE_LINK'] == '1' and DRIVES.is_symlink() else '$XDG_RUNTIME_DIR/rdp-drives'}"
        )
    print(f"Help  {BASE}/")


def uninstall(repo):
    if active_peer():
        raise SetupError("Disconnect RDP before uninstalling.")
    if not confirm("Disable Console RDP for your user and remove its optional GeoClue integration?"):
        return
    if packaged_telemetry():
        execute("systemctl", "--user", "disable", "--now", TELEMETRY_UNIT)
    if module_managed():
        if CONFIG.is_dir():
            private(CONFIG, True)
            write_private(CONFIG / "disabled", b"Disabled by console-rdp uninstall\n")
        execute("systemctl", "--user", "stop", UNIT)
        print(
            "Remove your username from services.console-rdp.users and rebuild NixOS to disable autostart."
        )
    else:
        execute("systemctl", "--user", "disable", "--now", UNIT)
    if not NIX_PACKAGE:
        geoclue(False)
    session_hook(False)
    profile_links(False)
    desktop_fallback(False)
    shortcut(False)
    print(f"Kept your settings and credentials in {CONFIG}.")
    if NIX_PACKAGE:
        if not module_managed() and confirm("Remove the dedicated Console RDP user profile?"):
            if NIX_PROFILE.is_symlink():
                NIX_PROFILE.unlink()
            for link in NIX_PROFILE.parent.glob("profile-*-link"):
                if re.fullmatch(r"profile-[0-9]+-link", link.name) and link.is_symlink():
                    link.unlink()
            execute("systemctl", "--user", "daemon-reload")
        return
    if repo and confirm("Remove the shared package and repository for all local users?"):
        if GEO_UNIT.exists():
            raise SetupError("Another user has enabled GeoClue. Keeping the shared package.")
        remove_package(repo)


def main():
    parser = argparse.ArgumentParser(prog="console-rdp", description=__doc__)
    parser.add_argument("--version", action="store_true", help="Print the installed product version and exit")
    parser.add_argument(
        "command",
        nargs="?",
        default="setup",
        choices=(
            "setup",
            "doctor",
            "serve",
            "status",
            "password",
            "uninstall",
            "configure",
            "login",
            "reauthorize",
        ),
    )
    parser.add_argument("--json", action="store_true", help="Machine-readable doctor output")
    args = parser.parse_args()
    if args.version:
        path = Path(__file__).with_name("VERSION")
        if not path.exists() and path.parent.name == "runtime":
            path = path.parent.parent / "VERSION"
        if not path.is_file():
            parser.error("No package version file. Run console-rdp --version from your installation.")
        print(path.read_text().strip())
        return 0
    if args.json and args.command != "doctor":
        parser.error("--json only applies to doctor")
    os.environ["PATH"] = SYSTEM_PATH
    os.umask(0o077)
    try:
        info = platform.freedesktop_os_release()
        repo = repository(info, platform.machine())
        if args.command == "login" and (os.getenv("SSH_CONNECTION") or os.getenv("SSH_TTY")):
            raise SetupError(
                "The login command is for local desktop autostart. Use console-rdp setup over SSH."
            )
        if args.command in ("setup", "configure", "reauthorize") and sys.stdin.isatty():
            adopt_desktop()
        if args.command == "doctor":
            return 0 if doctor(repo, info, args.json)[0] else 1
        if os.getuid() == 0:
            raise SetupError("Run as your regular desktop user. Setup requests sudo only when needed.")
        if args.command in ("serve", "login"):
            wait_for_desktop()
        if args.command == "serve":
            if not backend_loads():
                print(
                    "Session libraries missing. Run console-rdp setup on your desktop.", file=sys.stderr
                )
                return 77
            return serve() or 0
        elif args.command == "login":
            if (wayland_session() or x11_depth() in (24, 30, 32)) and (
                module_managed()
                or not run("systemctl", "--user", "is-enabled", "--quiet", UNIT).returncode
            ):
                import_display()
                execute("systemctl", "--user", "start", UNIT)
        elif args.command == "status":
            if wayland_session() and (status := portal_status()):
                print("Wayland  " + " ".join(f"{k}={v}" for k, v in status.items()), flush=True)
            return subprocess.call(["systemctl", "--user", "--no-pager", "--lines=0", "status", UNIT])
        elif not sys.stdin.isatty():
            raise SetupError("Run this command in a desktop terminal.")
        elif args.command == "reauthorize":
            reauthorize()
        elif args.command == "password":
            private(CONFIG, True)
            new_password(username())
            print("Password changed. New connections use the updated credential.")
        elif args.command == "uninstall":
            uninstall(repo)
        elif args.command == "setup" and not NIX_PACKAGE and Path(__file__).resolve() != SCRIPT:
            if doctor(repo, info)[1]:
                raise SetupError("Resolve the blocked checks before installing.")
            before = property_value("InvocationID")
            update_packages(repo)
            after = property_value("InvocationID")
            if before and after and before != after:
                os.environ["CONSOLE_RDP_PACKAGE_RESTART"] = after
            # This process already verified the session and replaced any
            # forwarded display. Do not ask twice across the installer handoff.
            os.environ.pop("SSH_CONNECTION", None)
            os.environ.pop("SSH_TTY", None)
            os.execv("/usr/bin/console-rdp", ["console-rdp", "configure"])
        else:
            if doctor(repo, info)[1]:
                raise SetupError("Resolve the blocked checks before continuing.")
            ensure_backend(repo)
            configure()
        return 0
    except (
        OSError,
        ValueError,
        EOFError,
        KeyboardInterrupt,
        SetupError,
        getpass.GetPassWarning,
        subprocess.SubprocessError,
    ) as e:
        error = str(e) or "Setup interrupted"
        if args.json:
            print(json.dumps({"ready": False, "error": error}))
        else:
            print(f"console-rdp: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    if sys.argv[1:2] == ["--dynamic"]:
        sys.exit(dynamic_cli(sys.argv[2:]))
    sys.exit(main())
