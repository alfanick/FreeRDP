# SPDX-License-Identifier: Apache-2.0
"""One-shot rdpctl service management. The exporter itself is a native binary."""

import argparse
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import subprocess
import sys

spec = importlib.util.spec_from_file_location("console_setup", Path(__file__).with_name("console-rdp-setup.py"))
setup = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = setup
spec.loader.exec_module(setup)

UNIT = "console-rdp-telemetry.service"
CONFIG = setup.CONFIG / "telemetry.conf"


def address(value):
    host, _, port = value.rpartition(":")
    if not port.isascii() or not port.isdecimal() or not 1 <= int(port) <= 65535 or "%" in host:
        raise ValueError("Expected an IPv4:port or [IPv6]:port address")
    if host.startswith("[") and host.endswith("]"):
        ip = ipaddress.IPv6Address(host[1:-1])
        normalized = f"[{ip}]"
    else:
        ip = ipaddress.IPv4Address(host)
        normalized = str(ip)
    return f"{normalized}:{int(port)}", ip


def manager(*args):
    result = setup.run("systemctl", "--user", *args, timeout=30)
    if result.returncode:
        raise setup.SetupError(result.stderr.strip() or f"systemctl --user {args[0]} failed")
    return result.stdout.strip()


def status():
    state = manager("show", UNIT, "-p", "ActiveState", "-p", "UnitFileState", "-p", "StatusText")
    fields = dict(line.split("=", 1) for line in state.splitlines() if "=" in line)
    active = fields.get("ActiveState") == "active"
    bind = None
    if CONFIG.exists() or CONFIG.is_symlink():
        setup.private(CONFIG.parent, True)
        bind = setup.read_config(CONFIG.name, {"BIND"})["BIND"]
    return {
        "enabled": fields.get("UnitFileState") in ("enabled", "enabled-runtime"),
        "active": active,
        "bind": bind,
        "url": (fields.get("StatusText") or None) if active else None,
        "config": str(CONFIG),
        "unit": UNIT,
    }


def check_unit():
    manager("daemon-reload")
    if not setup.packaged_telemetry():
        raise setup.SetupError("Cannot find the packaged telemetry service. Check systemctl --user cat " + UNIT)


def enable(value):
    bind = "auto"
    if value is not None:
        bind, ip = address(value)
    else:
        setup.private(CONFIG.parent, True)
        network = setup.read_config("network.conf", {"ADDRESS", "INTERFACE", "MONITOR", "PORT"})
        if int(network["PORT"]) == 9339:
            raise setup.SetupError("RDP uses port 9339. Run rdpctl telemetry on IP:PORT with a different port.")
        ip = ipaddress.ip_address(setup.resolve(network, setup.addresses()).ip)
    if ip.is_unspecified or ip.is_global:
        print("Warning: plain HTTP metrics will be reachable without authentication on this address.",
              file=sys.stderr)
    CONFIG.parent.mkdir(mode=0o700, exist_ok=True)
    setup.private(CONFIG.parent, True)
    check_unit()
    previous = status()
    if previous["bind"] == bind and previous["active"] and previous["enabled"]:
        return previous
    saved = CONFIG.read_bytes() if previous["bind"] is not None else None
    enabled = restarted = False
    setup.write_private(CONFIG, f"BIND={bind}\n".encode("ascii"))
    try:
        if setup.NIX_PACKAGE:
            setup.enable_nix_telemetry()
            enabled = True
            manager("daemon-reload")
        else:
            manager("enable", UNIT)
            enabled = True
        restarted = True
        manager("restart", UNIT)
        current = status()
        if not current["active"] or not current["url"]:
            raise setup.SetupError("The exporter did not report a listening address")
        return current
    except (setup.SetupError, OSError, subprocess.SubprocessError, KeyboardInterrupt):
        if saved is None:
            CONFIG.unlink(missing_ok=True)
        else:
            setup.write_private(CONFIG, saved)
        if restarted:
            manager("stop", UNIT)
        if enabled and not previous["enabled"]:
            manager("disable", UNIT)
        if restarted and previous["active"]:
            manager("start", UNIT)
        raise


def disable():
    check_unit()
    manager("disable", "--now", UNIT)
    if CONFIG.exists() or CONFIG.is_symlink():
        setup.private(CONFIG.parent, True)
        setup.private(CONFIG)
        CONFIG.unlink()
    return status()


def main():
    os.environ["PATH"] = setup.SYSTEM_PATH
    parser = argparse.ArgumentParser(prog="rdpctl telemetry", description=__doc__)
    parser.add_argument("action", choices=("on", "off", "status"))
    parser.add_argument("bind", nargs="?")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    if args.bind and args.action != "on":
        parser.error("Only telemetry on accepts an address")
    try:
        if args.action == "on":
            result = enable(args.bind)
        elif args.action == "off":
            result = disable()
        else:
            result = status()
    except (ValueError, OSError, setup.SetupError, subprocess.SubprocessError) as exc:
        if args.json:
            print(json.dumps({"error": str(exc)}))
        else:
            print(f"rdpctl telemetry: {exc}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(result))
    else:
        print("Telemetry", "enabled" if result["enabled"] else "disabled",
              "and", "running" if result["active"] else "stopped")
        if result["url"]:
            print(result["url"])
        if result["bind"]:
            print("Config", CONFIG)
    return 0


if __name__ == "__main__":
    sys.exit(main())
