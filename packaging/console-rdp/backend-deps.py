#!/usr/bin/python3
# SPDX-License-Identifier: Apache-2.0
"""Combine two linker dependency reports into a single native package."""

from itertools import product
from pathlib import Path
import sys


def dependencies(report, kind):
    text = report.read_text().strip()
    if kind == "deb":
        key, _, fields = text.partition("=")
        if key != "shlibs:Depends":
            raise ValueError(f"Missing dpkg-shlibdeps report in {report}")
        entries = set(fields.split(", "))
    elif kind == "rpm":
        entries = {x for x in text.splitlines() if not x.startswith("libconsole-rdp-")}
    else:
        raise ValueError(kind)
    if not entries or any(x.startswith(("libconsole-rdp-", "libfreerdp", "libwinpr")) for x in entries):
        raise ValueError(f"Invalid dependency report in {report}")
    return entries


def combine(x11, portal, kind):
    # A provider required by both closures remains mandatory even when the
    # binaries use different versioned symbols from that provider.
    def provider(term):
        return term.split("(", 1)[0].strip()

    required = {provider(t) for t in x11} & {provider(t) for t in portal}
    common = sorted(t for t in (x11 | portal) if provider(t) in required)
    xonly, ponly = sorted(x11.difference(common)), sorted(portal.difference(common))
    if not any(t.lower().startswith("libx11") for t in xonly) or not all(
        any(t.startswith(name) for t in ponly) for name in ("libei", "libwayland-client")
    ):
        raise ValueError(f"Backends are not independent: X11 {xonly}, Wayland {ponly}")
    if kind == "deb":
        versioned = {provider(t) for t in common if " (" in t}
        common = [t for t in common if t not in versioned]
        # Debian has no grouped Depends. (X1 AND X2) OR (P1 AND P2)
        # is equivalent to the conjunction of every pair (Xi OR Pj).
        alternatives = [f"{x} | {p}" for x, p in product(xonly, ponly)]
    else:
        alternatives = [f"(({' and '.join(xonly)}) or ({' and '.join(ponly)}))"]
    return ", ".join(common + alternatives)


if __name__ == "__main__":
    kind, directory = sys.argv[1:]
    print(combine(*(dependencies(Path(directory) / f"{b}.deps", kind) for b in ("x11", "portal")), kind))
