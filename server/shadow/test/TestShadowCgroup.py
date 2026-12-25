#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""One short RDP smoke test in a disposable Linux VM with two or more vCPUs.

Use the X11 dependencies of TestShadowSpeakerContinuity, cgroup v2 with CPU
delegation, PSI, and user/network namespaces. A minimal kernel also needs
veth, sch_netem, inet_diag and tcp_diag for the isolated link and ss checks.
Run once per configuration in a fresh, private delegated scope inside the VM.

  systemd-run --user --scope -p Delegate=cpu python3 -B TestShadowCgroup.py BUILD
  systemd-run --user --scope -p Delegate=cpu python3 -B TestShadowCgroup.py BUILD --weight 200
  systemd-run --user --scope -p Delegate=cpu python3 -B TestShadowCgroup.py BUILD --nice 3
  systemd-run --user --scope -p Delegate=cpu python3 -B TestShadowCgroup.py BUILD --quota 160

Quota is in thousandths of one CPU. The guest should have no tighter outer
quota. The server and a busy competitor share one vCPU in sibling groups.
The private displays, audio source and client run on the other vCPU.
Timing and late speaker counters are diagnostic. This does not score decoded
audio or establish a benefit for any particular scheduler setting.
"""
import argparse
import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from TestShadowSpeakerContinuity import MusicLab, music, pin_libraries, run


def delegate():
    """Only touch a fresh delegated scope. Its owner reaps it when we exit."""
    path = Path("/proc/self/cgroup").read_text().strip().removeprefix("0::/")
    root = Path("/sys/fs/cgroup")
    group = (root / path).resolve()
    if (not group.is_relative_to(root) or group == root or
            (group / "cgroup.procs").read_text().split() != [str(os.getpid())] or
            any(child.is_dir() for child in group.iterdir()) or
            "cpu" not in (group / "cgroup.controllers").read_text().split()):
        raise RuntimeError("Run in a new guest scope with Delegate=cpu")
    (group / "fixture").mkdir()
    (group / "fixture/cgroup.procs").write_text(str(os.getpid()))
    (group / "cgroup.subtree_control").write_text("+cpu")
    for name in ("server", "rival"):
        (group / name).mkdir()
    return group


class GuestLab(MusicLab):
    def prefix(self, group):
        # exec preserves the PID used for server status and process accounting.
        return ("sh", "-ec", 'echo $$ > "$1"; shift; exec "$@"', "join",
                str(self.args.group / group / "cgroup.procs"), "taskset", "-c", str(self.args.cpu))

    def start(self, *cmd, **kwargs):
        if "FREERDP_SHADOW_ADAPTIVE" in kwargs.get("env", {}):
            cmd = (*self.prefix("server"), "nice", "-n", str(self.args.nice), *cmd)
        return super().start(*cmd, **kwargs)

    def report(self, scene, **values):
        self.echo = values

    def check_pressure(self):
        cfg = self.args
        if os.sched_getaffinity(self.shadow.pid) != {cfg.cpu}:
            raise RuntimeError("Incorrect server affinity")
        if os.getpriority(os.PRIO_PROCESS, self.shadow.pid) != os.nice(0) + cfg.nice:
            raise RuntimeError("Server nice increment was ineffective")
        song = self.stack.enter_context(tempfile.TemporaryFile(dir=self.work))
        music(24).tofile(song)
        song.seek(0)
        rival = self.start(*self.prefix("rival"), "yes", stdout=subprocess.DEVNULL)
        player = self.start("pacat", "--device=desktop", "--playback", "--raw", "--rate=48000",
                            "--channels=2", "--format=s16le", "--latency-msec=25", stdin=song)
        time.sleep(0.5)
        self.typing("busy")
        status = self.status()
        if rival.poll() is not None or player.poll() is not None or not status.get("speaker_bytes"):
            raise RuntimeError("Missing playback or competitor")
        if not cfg.baseline:
            expected = {"scheduler_enabled": True, "scheduler_eligible_cpus": 1,
                        "scheduler_cpu_weight": cfg.weight}
            if cfg.quota:
                expected["scheduler_quota_milli"] = cfg.quota
            for key, value in expected.items():
                if status.get(key) != value:
                    raise RuntimeError(f"Expected {key}={value}, got {status.get(key)}")
            if "scheduler_psi_ppm" not in status:
                raise RuntimeError("Missing PSI on guest. Check cpu.pressure")
        return dict(self.echo, **{k: v for k, v in status.items()
                                 if k.startswith(("scheduler_", "speaker_"))})


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--weight", type=int, choices=(100, 150, 200), default=100)
    parser.add_argument("--nice", type=int, choices=(0, 3, 5), default=0)
    parser.add_argument("--quota", type=int, default=0)
    parser.add_argument("--baseline", action="store_true", help="accept a build without scheduler metrics")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="1920x1080", right=False, keys=24, mode="auto",
                        link="lan", udp=False, codec="aac", dynamic_quality=True, samples=None)
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) < 2 or (args.quota and not 100 <= args.quota <= 1000):
        parser.error("need at least two vCPUs and either no quota or 100–1000 milli-CPUs")
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        if os.geteuid() == 0:
            parser.error("Run as an unprivileged user inside the test VM")
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__,
                              *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("Private network namespace required")
    args.group = delegate()
    (args.group / "server/cpu.weight").write_text(str(args.weight))
    if args.quota:
        (args.group / "server/cpu.max").write_text(f"{args.quota * 100} 100000")
    args.cpu = cpus[0]
    os.sched_setaffinity(0, {cpus[1]})
    args.client_build = args.client_build or args.build
    os.environ["LD_LIBRARY_PATH"] = pin_libraries(args.client_build)
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        with contextlib.redirect_stdout(io.StringIO()):
            lab = GuestLab(args, stack, Path(work))
            result = lab.check_pressure()
    print(json.dumps(result))


if __name__ == "__main__":
    main()
