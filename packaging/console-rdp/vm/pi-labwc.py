#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the stock locker only inside pi-install's disposable ARM64 guest."""
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import time

vm = Path(os.environ["VM_DIR"])
guest = Path(__file__).resolve().with_name("guest")
desktop = "systemd-run --user --wait --pipe --quiet --collect "


def remote(command, *, expected=0, terminal=False):
    args = [guest, "ssh"]
    if terminal:
        args.append("-tt")
    result = subprocess.run(args + [command], stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, timeout=60, text=True)
    if result.returncode != expected:
        raise RuntimeError(f"Unexpected guest status {result.returncode} for {command}")
    return result.stdout.strip()


def blocked(stage):
    state = remote('loginctl show-session "$(loginctl show-seat seat0 -p ActiveSession --value)" '
                   '-p LockedHint --value')
    info = json.loads(remote(desktop + "console-rdp doctor --json", expected=1))
    check = info["checks"]["Wayland"]
    assert not info["ready"] and check["status"] == "blocked"
    assert "labwc" in check["detail"] and "X11 (Openbox)" in check["detail"]
    assert "raspberry-pi.md" in check["detail"]
    remote("test ! -e ~/.config/console-rdp/network.conf && "
           "! systemctl --user is-active --quiet console-rdp.service && "
           "test -z \"$(ss -nltH 'sport = :3389 or sport = :3399')\"")
    print(f"{stage}: LockedHint={state}, sharing blocked", flush=True)
    return state


def lock(unit):
    # Use the Pi's own lock command. Wait for the locker's readiness byte
    # rather than treating the existence of a process as a lock signal.
    remote(f"""set -e
ready="$XDG_RUNTIME_DIR/{unit}.ready"
rm -f "$ready" "$XDG_RUNTIME_DIR/{unit}.unlocked"
systemd-run --user --quiet --collect --unit={unit} sh -c \
'swaylock -p --ready-fd 3 3>"$XDG_RUNTIME_DIR/{unit}.ready" && touch "$XDG_RUNTIME_DIR/{unit}.unlocked"'
for i in {{1..100}}; do test ! -s "$ready" || exit 0; sleep .2; done
exit 1""")


def unlock():
    # Enter only the disposable guest password via its local virtual keyboard.
    # This exercises the real PAM locker even when the compositor has no IPC
    # for lock state. Never put the password on the command line or in logs.
    password = (vm / "pass").read_text().strip()
    assert re.fullmatch("[a-f0-9]{28}", password)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as monitor:
        monitor.settimeout(5)
        monitor.connect(str(vm / "monitor.sock"))
        for key in ["esc", *password, "ret"]:
            reply = bytearray()
            while b"(qemu) " not in reply:
                part = monitor.recv(4096)
                if not part:
                    raise RuntimeError("Lost the guest monitor")
                reply.extend(part)
            monitor.sendall(f"sendkey {key} 60\n".encode())
            time.sleep(.22)


def main():
    if not vm.is_absolute() or vm.stat().st_uid != os.getuid() or vm.stat().st_mode & 0o077:
        raise ValueError("Expected a private VM directory")
    remote('test -e /etc/console-rdp-vm && test "$(hostname)" = pi-console-vm && '
           'test "$(dpkg --print-architecture)" = arm64 && pgrep -x labwc')
    protocols = remote(desktop + "wayland-info")
    names = set(re.findall(r"interface: '([^']+)'", protocols))
    assert {"zwlr_virtual_pointer_manager_v1", "zwp_virtual_keyboard_manager_v1",
            "zwlr_data_control_manager_v1", "ext_session_lock_manager_v1"}.issubset(names)
    assert "hyprland_lock_notifier_v1" not in names
    print("Wayland control protocols present, no Hyprland lock notifier", flush=True)
    setup = remote("console-rdp setup", terminal=True, expected=1)
    assert "labwc" in setup and "X11 (Openbox)" in setup
    initial = blocked("Desktop")
    lock("console-vm-lock")
    locked = blocked("Pi swaylock ready")
    remote("systemctl --user kill --signal=SIGKILL console-vm-lock.service")
    remote("for i in {1..100}; do pgrep -x swaylock >/dev/null || exit 0; sleep .2; done; exit 1")
    # The compositor keeps an opaque surface after a locker crash. Check
    # the solid fill in memory without recording any desktop screenshots.
    remote(desktop + """bash -ec 'grim -s 0.1 -t ppm - | python3 -c "
import sys
pixels = sys.stdin.buffer.read().split(bytes([10]), 3)[-1]
assert len(pixels) > 3 and pixels == pixels[:3] * (len(pixels) // 3)
"'""")
    crashed = blocked("Locker gone, compositor still blanked")
    lock("console-vm-recovery")
    # Readiness signals the compositor lock, before the Pi UI is mapped.
    # Wait for the new surface to replace the solid fallback before typing.
    remote(desktop + """bash -ec 'for i in {1..30}; do
grim -s 0.1 -t ppm - | python3 -c "
import sys
pixels = sys.stdin.buffer.read().split(bytes([10]), 3)[-1]
assert len(pixels) > 3 and pixels != pixels[:3] * (len(pixels) // 3)
" && exit 0
sleep .2
done; exit 1'""")
    unlock()
    remote('for i in {1..100}; do test ! -f "$XDG_RUNTIME_DIR/console-vm-recovery.unlocked" '
           '|| exit 0; sleep .2; done; exit 1')
    unlocked = blocked("Local unlock")
    assert initial == locked == crashed == unlocked == "no", "Review changed lock reporting"


if __name__ == "__main__":
    main()
