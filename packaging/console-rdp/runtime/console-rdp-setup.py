#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""Install, configure and run Console RDP from your Linux X11 desktop."""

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
LIB = Path("/usr/lib/console-rdp")
SCRIPT = LIB / "console-rdp-setup.py"
SHADOW = LIB / "shadow"
UNIT = "console-rdp.service"
HOME = Path.home()
CONFIG = HOME / ".config/console-rdp"
TLS = CONFIG / "freerdp/shadow"
SAM = CONFIG / "SAM"
KEY = TLS / "shadow.key"
CERT = TLS / "shadow.crt"
DRIVES = HOME / "RDP-Drives"
GEO_UNIT = Path("/etc/systemd/system/console-rdp-geoclue@.service")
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
        if self.manager == "apt":
            return (
                f"Types: deb\nURIs: {BASE}/apt/{self.release}/\nSuites: ./\n"
                f"Architectures: amd64 arm64\nSigned-By: {self.key}\n"
            )
        return (
            "[console-rdp]\nname=Console RDP\n"
            f"baseurl={BASE}/rpm/{self.release}/$basearch/\n"
            f"enabled=1\ngpgcheck=1\nrepo_gpgcheck=1\ngpgkey=file://{self.key}\n"
            "includepkgs=console-rdp\n"
        )


def repository(info, machine):
    if machine not in ("x86_64", "aarch64"):
        return None
    distro, version = info.get("ID"), info.get("VERSION_ID", "")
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
    elif distro == "debian" and version == "13":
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
    if exists and repo.file.read_text() != repo.content():
        raise SetupError(f"Existing {repo.file} differs. Inspect this repository before continuing.")
    installed = system_file(repo.key)
    if installed:
        verified_key(repo.key, tmp)
    return exists, installed


def update_packages(repo):
    print(f"\nSigned {repo.manager.upper()} repository  {BASE}\nSigning key  {FINGERPRINT}")
    print("This installs or upgrades console-rdp and its dependencies for the system.")
    print("An upgrade restarts running Console RDP services for all users.")
    print("Clients will disconnect. Finish any transfers and reconnect after the upgrade.")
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
        if not exists:
            source = Path(tmp) / repo.file.name
            source.write_text(repo.content())
            execute("sudo", "install", "-Dm0644", source, repo.file)
            rollback.callback(execute, "sudo", "rm", "-f", "--", repo.file)
        if repo.manager == "apt":
            execute("sudo", "apt-get", "-o", "APT::Update::Error-Mode=any", "update")
            execute("sudo", "apt-get", "--no-remove", "install", "console-rdp")
        else:
            action = "install" if run("rpm", "-q", "console-rdp").returncode else "upgrade"
            execute(
                "sudo",
                "dnf",
                "--refresh",
                "--setopt=obsoletes=False",
                action,
                "console-rdp",
            )
        if not SHADOW.is_file() or not SCRIPT.is_file():
            raise SetupError("Package installation did not complete.")
        rollback.pop_all()


def remove_package(repo):
    with tempfile.TemporaryDirectory() as tmp:
        exists, installed = repo_files(repo, tmp)
    if repo.manager == "apt":
        execute("sudo", "apt-get", "remove", "console-rdp")
    else:
        execute("sudo", "dnf", "remove", "--no-autoremove", "console-rdp")
    if SHADOW.exists():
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


def x11_depth():
    display = os.environ.get("DISPLAY")
    if not display or os.environ.get("XDG_SESSION_TYPE") == "wayland":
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
    listed = run(SHADOW, "/monitors")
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
    "KBPS": "26000",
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
        ("TOUCH", "Enable touch and pen input via uinput?", "1"),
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
    if settings["TOUCH"] == "1" and not os.access("/dev/uinput", os.W_OK):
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
    geo = settings["LOCATION"] == "1" and confirm(
        "Install the system GeoClue bridge for authorized apps (requires sudo)?",
        owns_geo(),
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
        ("KBPS", perf["KBPS"], 500, 100000),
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
    winpr = ctypes.CDLL(str(LIB / "lib/libconsole-rdp-winpr3.so.3"))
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


def recover_drive_mount(runtime):
    """A killed service can take FUSE's auto_unmount helper down with it."""
    if not runtime or not os.path.isabs(runtime):
        return
    base = Path(runtime)
    link = base / "rdp-drives"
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
        try:
            target.lstat()
            return  # A live mount is never ours to detach.
        except OSError as error:
            if error.errno != errno.ENOTCONN:
                return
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


def serve():
    if os.environ.get("XDG_SESSION_TYPE") == "wayland":
        raise SetupError("Console RDP requires a real X11 session.")
    network, sharing, perf = configuration()
    private(SAM)
    username()
    fingerprint()
    address = resolve(network, addresses())
    if sharing["DRIVES"] != "0" and sharing["DRIVE_LINK"] == "1":
        recover_drive_mount(os.environ.get("XDG_RUNTIME_DIR"))
    env = {k: v for k, v in os.environ.items() if not k.startswith(FEATURE)}
    env.update({FEATURE + k: v for k, v in (sharing | perf).items() if v and v != "0"})
    env["FREERDP_SHADOW_INTERFACE"] = address.interface
    env["XDG_CONFIG_HOME"] = str(CONFIG)
    command = [
        "stdbuf",
        "-oL",
        str(SHADOW),
        f"/bind-address:{address.host}",
        f"/port:{network['PORT']}",
        f"/monitors:{network['MONITOR']}",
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
                process.wait(timeout=4)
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


def property_value(name):
    return run("systemctl", "--user", "show", "--value", "-p", name, UNIT).stdout.strip()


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


def doctor(repo, info, as_json=False):
    checks = {}

    def record(key, status, message):
        checks[key] = {"status": status, "detail": message}

    depth = x11_depth()
    record(
        "platform",
        "ok" if repo else "blocked",
        f"{info.get('PRETTY_NAME', 'Linux')} {platform.machine()}",
    )
    record(
        "X11",
        "ok" if depth in (24, 30, 32) else "blocked",
        f"depth {depth}" if depth else "Open a terminal in an X11 session. Wayland is unsupported.",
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
            record(
                "autostart",
                "warning",
                "Desktop does not currently activate graphical-session.target.",
            )
    record(
        "server",
        "ok" if SHADOW.is_file() else "install",
        str(SHADOW) if SHADOW.is_file() else "console-rdp package required",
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
        ("touch / pen", os.access("/dev/uinput", os.W_OK), "uinput access"),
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


def summary(address, network, sharing, perf, user, geo):
    print(
        f"\nConsole RDP    {address.host}:{network['PORT']} on {address.interface}"
        f"\nLogin          {user} (NLA, one client at a time)"
        f"\nMonitor        {network['MONITOR']}    Display fit {sharing['ASPECT'] or 'native'}"
        f"\nGraphics       {perf['QUALITY']}    {perf['FPS']}–{perf['MAX_FPS']} FPS    {perf['KBPS']} kbps"
        f"\nExperimental   {perf['EXPERIMENTAL_CODEC']}"
        f"\nTransport      {'TCP + optional UDP' if perf['UDP'] == '1' else 'TCP only'}"
        f"    VAAPI {'auto' if perf['HWACCEL'] == 'auto' else 'off'}"
    )
    extras = [
        k.lower() for k in ("AUDIO", "MICROPHONE", "CAMERA", "TOUCH", "LOCATION") if sharing[k] != "0"
    ]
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


def desktop_fallback(enabled):
    # Some X11 desktops never activate graphical-session.target. Still use the
    # same service, importing the X11 environment once at graphical login.
    if AUTOSTART.exists() or AUTOSTART.is_symlink():
        if AUTOSTART.is_symlink() or not AUTOSTART.is_file() or AUTOSTART.read_text() != DESKTOP_ENTRY:
            if enabled:
                raise SetupError(f"Cannot install desktop autostart over an existing {AUTOSTART}.")
            return
        if not enabled:
            AUTOSTART.unlink()
    elif enabled:
        AUTOSTART.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with AUTOSTART.open("x") as entry:
            entry.write(DESKTOP_ENTRY)


def import_display():
    if not os.environ.get("DISPLAY"):
        raise SetupError("Run this command from an X11 terminal.")
    keys = [k for k in ("DISPLAY", "XAUTHORITY", "XDG_SESSION_TYPE") if os.environ.get(k)]
    execute("systemctl", "--user", "import-environment", *keys)


def configure():
    if x11_depth() not in (24, 30, 32):
        raise SetupError("Requires an X11 desktop at depth 24, 30 or 32.")
    fragment = property_value("FragmentPath")
    if fragment and Path(fragment).resolve() != Path("/usr/lib/systemd/user") / UNIT:
        raise SetupError(
            f"An existing unit overrides the packaged one at {fragment}. "
            "Back up and retire it before continuing."
        )
    if CONFIG.exists() or CONFIG.is_symlink():
        private(CONFIG, True)
    current, sharing, perf = {}, {}, {}
    if (CONFIG / "network.conf").exists():
        current, sharing, perf = configuration()
    previous = (current.copy(), sharing.copy(), perf.copy())
    network = choose_network(current, addresses())
    available = monitors()
    default = current.get("MONITOR", next((n for n, s in available.items() if "primary" in s), "0"))
    index = list(available).index(default) if default in available else 0
    network["MONITOR"] = list(available)[
        menu("Which monitor should be shared?", list(available.values()), index)
    ]
    sharing, perf, geo = choose_features(sharing, perf)
    address = resolve(network, addresses())
    user = username()
    summary(address, network, sharing, perf, user, geo)
    print("Anyone with this RDP login who can reach the listener can control your existing desktop.")
    if not confirm("Save settings and enable automatic startup at graphical login?", True):
        raise SetupError("User configuration unchanged.")
    for directory in (CONFIG, TLS.parent, TLS):
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        private(directory, True)
    if not SAM.exists():
        new_password(user)
    fp = certificate(address)
    if geo or owns_geo():
        try:
            geoclue(geo)
        except (OSError, subprocess.CalledProcessError):
            if not geo:
                raise
            print("GeoClue integration unavailable. Continuing with the local location command only.")
    save_config("network.conf", network)
    save_config("sharing.conf", sharing, FEATURE)
    # Leave the default implicit so older launchers can still read this file.
    saved_perf = perf.copy()
    if saved_perf["EXPERIMENTAL_CODEC"] == "off":
        del saved_perf["EXPERIMENTAL_CODEC"]
    save_config("performance.conf", saved_perf, FEATURE)
    shortcut(sharing["DRIVE_LINK"] == "1" and sharing["DRIVES"] != "0")
    execute("systemctl", "--user", "daemon-reload")
    execute("systemctl", "--user", "enable", UNIT)
    graphical = run("systemctl", "--user", "is-active", "--quiet", "graphical-session.target")
    desktop_fallback(graphical.returncode != 0)
    upgraded = os.environ.pop("CONSOLE_RDP_PACKAGE_RESTART", "")
    if (
        upgraded
        and upgraded == property_value("InvocationID")
        and previous == (network, sharing, perf)
        and listener(address, network["PORT"])
    ):
        print("The package manager already restarted your service with these settings.")
    elif active_peer():
        print("Keeping your connected session. Settings take effect at next login or after")
        print(f"  systemctl --user restart {UNIT}")
    else:
        import_display()
        execute("systemctl", "--user", "restart", UNIT)
        for _ in range(30):
            if listener(address, network["PORT"]):
                break
            time.sleep(0.2)
        else:
            raise SetupError(
                f"Could not verify the listener. Check journalctl --user -u {UNIT} -n 40. "
                "Check if another service uses this port, then run console-rdp setup."
            )
        print(f"\nListening on {address.interface} only.")
    print(
        f"\nWindows App on iPad → Add PC → {address.host}:{network['PORT']}"
        f"\nUsername  {user}\nVerify TLS SHA-256  {fp}"
        f"\n\nYour settings\n  {CONFIG}/network.conf\n  {CONFIG}/sharing.conf\n  {CONFIG}/performance.conf"
        f"\nPrivate credentials\n  {SAM}\n  {CERT}\n  {KEY}"
        f"\nService  /usr/lib/systemd/user/{UNIT}"
        "\n\nconsole-rdp setup    console-rdp doctor    console-rdp password    rdpctl status"
    )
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
    execute("systemctl", "--user", "disable", "--now", UNIT)
    geoclue(False)
    desktop_fallback(False)
    shortcut(False)
    print(f"Kept your settings and credentials in {CONFIG}.")
    if repo and confirm("Remove the shared package and repository for all local users?"):
        if GEO_UNIT.exists():
            raise SetupError("Another user has enabled GeoClue. Keeping the shared package.")
        remove_package(repo)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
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
        ),
    )
    parser.add_argument("--json", action="store_true", help="Machine-readable doctor output")
    args = parser.parse_args()
    if args.json and args.command != "doctor":
        parser.error("--json only applies to doctor")
    os.environ["PATH"] = SYSTEM_PATH
    os.umask(0o077)
    try:
        info = platform.freedesktop_os_release()
        repo = repository(info, platform.machine())
        if args.command == "doctor":
            return 0 if doctor(repo, info, args.json)[0] else 1
        if os.getuid() == 0:
            raise SetupError("Run as your regular desktop user. Setup requests sudo only when needed.")
        if args.command == "serve":
            serve()
        elif args.command == "login":
            if (
                x11_depth() in (24, 30, 32)
                and not run("systemctl", "--user", "is-enabled", "--quiet", UNIT).returncode
            ):
                import_display()
                execute("systemctl", "--user", "start", UNIT)
        elif args.command == "status":
            return subprocess.call(["systemctl", "--user", "--no-pager", "--lines=0", "status", UNIT])
        elif not sys.stdin.isatty():
            raise SetupError("Run this command in a desktop terminal.")
        elif args.command == "password":
            private(CONFIG, True)
            new_password(username())
            print("Password changed. New connections use the updated credential.")
        elif args.command == "uninstall":
            uninstall(repo)
        elif args.command == "setup" and Path(__file__).resolve() != SCRIPT:
            if doctor(repo, info)[1]:
                raise SetupError("Resolve the blocked checks before installing.")
            before = property_value("InvocationID")
            update_packages(repo)
            after = property_value("InvocationID")
            if before and after and before != after:
                os.environ["CONSOLE_RDP_PACKAGE_RESTART"] = after
            os.execv("/usr/bin/console-rdp", ["console-rdp", "configure"])
        else:
            if args.command == "setup" and doctor(repo, info)[1]:
                raise SetupError("Resolve the blocked checks before continuing.")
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
    sys.exit(main())
