#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Collect the server and web add-on inventory, including distro source versions."""
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import subprocess
import sys

from metadata import CATALOG, CORE, PACKAGES, RELEASE, REPO, TAG, VERSION, WEB

app, dest, web_root, library_map = map(Path, sys.argv[1:])
web = web_root / "usr/lib/console-rdp-web"
release = platform.freedesktop_os_release()
product = VERSION
upstream, revision = Path(__file__).with_name("UPSTREAM").read_text().split()
components = {}
debian = release["ID"] in ("ubuntu", "debian")


def output(*args):
    return subprocess.check_output(args, text=True, stderr=subprocess.DEVNULL).strip()


def package(path):
    if release["ID"] == "arch":
        name, version = output("pacman", "-Qo", "--", path).rsplit(" ", 2)[-2:]
        info = output("pacman", "-Qi", "--", name)
        license_name = next(line.split(":", 1)[1].strip() for line in info.splitlines()
                            if line.startswith("Licenses "))
        return name, version, f"{name}={version}", license_name
    if not debian:
        return output("rpm", "-qf", "--qf", "%{NAME}|%{VERSION}-%{RELEASE}|%{SOURCERPM}|%{LICENSE}", path).split("|")
    for name in (str(path), str(path).removeprefix("/usr")):
        try:
            owner = output("dpkg-query", "-S", name).split(": ")[0]
            return output("dpkg-query", "-W", "-f=${Package}|${Version}|${source:Package}=${source:Version}|", owner).split("|")
        except subprocess.CalledProcessError:
            continue
    raise ValueError(f"No system library owner for {path}")


closures = {
    backend: output("ldd", app / backend / "shadow").splitlines()
    for backend in ("x11", "portal")
}
closures["telemetry"] = output("ldd", app / "telemetry").splitlines()
closures["web-native"] = output("ldd", web / "web-native").splitlines()
owners = {}
sonames = {}
lookup = {}
for backend, rows in closures.items():
    for row in rows:
        parts = row.split()
        if len(parts) >= 3 and parts[1] == "=>":
            path = Path(parts[2]).resolve(strict=True)
            if not path.is_relative_to(app):
                owners.setdefault(path, set()).add(backend)
                if backend != "telemetry":
                    sonames.setdefault(path, set()).add(parts[0])
for path, backends in owners.items():
    name, version, src, license_name = package(path)
    for soname in sonames.get(path, ()):
        if lookup.setdefault(soname, name) != name:
            raise ValueError(f"Ambiguous owner for {soname}")
    required = "telemetry" in backends or {"x11", "portal"} <= backends
    item = {"type": "library", "name": name, "version": version, "scope": "required" if required else "optional",
            "properties": [{"name": "console-rdp:distribution-source", "value": src},
                           {"name": "console-rdp:used-by", "value": ",".join(sorted(backends))}]}
    if license_name:
        item["licenses"] = [{"license": {"name": license_name}}]
    components[name] = item
library_map.write_text(json.dumps(lookup, sort_keys=True) + "\n")
if not any(n.startswith(("libavcodec", "ffmpeg")) for n in components):
    raise ValueError("Missing FFmpeg library in dependency inventory")
if not any(n.startswith(("libaom", "aom")) for n in components):
    raise ValueError("Missing libaom library in dependency inventory")
for path in sorted(app.rglob("*.so.3")):
    name = str(path.relative_to(app))
    components[name] = {"type": "library", "name": name, "version": upstream + "+console." + product,
                        "properties": [{"name": "console-rdp:upstream-commit", "value": revision}],
                        "hashes": [{"alg": "SHA-256", "content": sha256(path.read_bytes()).hexdigest()}]}
web_components = []
for manifest in ("go-modules.txt", "wasm-modules.txt"):
    for line in (web_root / "usr/share/doc/console-rdp-web/licenses" / manifest).read_text().splitlines():
        name, version = line.split()
        web_components.append({"type": "library", "name": name, "version": version})
for path in (web / "console-rdp-web", web / "web-native", *sorted((web / "dist").glob("*.wasm"))):
    web_components.append({"type": "file", "name": str(path.relative_to(web)),
                           "hashes": [{"alg": "SHA-256", "content": sha256(path.read_bytes()).hexdigest()}]})


def application(name):
    info = PACKAGES[name]
    contact = CATALOG["maintainer"]
    return {
        "type": "application", "name": name, "version": product,
        "description": info["summary"],
        "supplier": {"name": contact["name"], "contact": [
            {"name": contact["name"], "email": contact["email"]},
        ]},
        "licenses": [{"expression": info["license"]}],
        "externalReferences": [
            {"type": "website", "url": info["homepage"]},
            {"type": "vcs", "url": f"{REPO}/tree/{TAG}"},
            {"type": "documentation", "url": f"{REPO}/blob/{TAG}/{info['readme']}"},
            {"type": "issue-tracker", "url": f"{REPO}/issues"},
            {"type": "release-notes", "url": RELEASE},
        ],
    }


components[WEB] = dict(application(WEB), scope="optional", components=web_components)
doc = {"bomFormat": "CycloneDX", "specVersion": "1.5", "version": 1,
       "metadata": {"component": application(CORE)},
       "components": [components[k] for k in sorted(components)]}
if release["ID"] == "arch":
    file = f"console-rdp-{os.environ['PACMAN_LANE']}-{product}-{os.environ['PACMAN_REVISION']}-x86_64.cdx.json"
else:
    file = f"console-rdp-{product}-{release['ID']}-{release['VERSION_ID']}-{platform.machine()}.cdx.json"
(dest / file).write_text(json.dumps(doc, indent=2) + "\n")
