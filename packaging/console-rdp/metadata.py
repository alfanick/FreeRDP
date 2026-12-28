#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build native metadata, offline documentation and release information. No network access."""

from datetime import datetime, timezone
from email.utils import format_datetime
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys
import textwrap
from urllib.parse import urljoin

import appstream

BASE = Path(__file__).resolve().parent
ROOT = BASE.parents[1]
DOCS = ROOT / "docs/console-rdp"
VERSION = (BASE / "VERSION").read_text().strip()
CATALOG = json.loads((BASE / "catalog.json").read_text())
HISTORY = json.loads((BASE / "history.json").read_text())
CORE, WEB = "console-rdp", "console-rdp-web"
PACKAGES = CATALOG["packages"]
REPO = CATALOG["repository"]
CONTACT = "{name} <{email}>".format(**CATALOG["maintainer"])
TAG = f"console-rdp-v{VERSION}"
RELEASE = f"{REPO}/releases/tag/{TAG}"


def number(version):
    return tuple(map(int, version.split(".")))


def history(name):
    first = "0.7.0" if name == WEB else "0.1.0"
    return [item for item in HISTORY if number(item["version"]) >= number(first)]


def package(name):
    return dict(PACKAGES[name], name=name, maintainer=CATALOG["maintainer"])


def update():
    upstream, commit = (BASE / "UPSTREAM").read_text().split()
    return {
        "schema": 1,
        "product": "Console RDP",
        "version": VERSION,
        "tag": TAG,
        "release": RELEASE,
        "issues": REPO + "/issues",
        "source": f"{REPO}/tree/{TAG}",
        "checksums": f"{REPO}/releases/download/{TAG}/SHA256SUMS",
        "upstream": {"name": "FreeRDP", "version": upstream, "commit": commit},
        "maintainer": CATALOG["maintainer"],
        "packages": {name: package(name) for name in PACKAGES},
        "pacman_backends": CATALOG["backends"],
        "upgrade": {
            "match_package_revision": True,
            "restart_active_units_on": ["apt", "dnf", "pacman"],
            "session_interruption_on_restart": True,
            "coinstall": "Upgrade or roll back the server, installed Web client and any pacman backends together. Match the full package revision.",
            "user_units": ["console-rdp.service", "console-rdp-telemetry.service"],
            "restart": "APT, DNF and pacman restart active user services. Stopped services stay stopped. NixOS uses its declared configuration.",
            "impact": "Finish redirected file transfers first. Reconnect to the same desktop after the restart. Relaunch temporary Web shares.",
            "verify": ["console-rdp --version", "console-rdp doctor --json", "rdpctl status"],
            "guide": f"{REPO}/blob/{TAG}/docs/console-rdp/repositories.md",
        },
        "releases": [
            dict(entry, notes=f"{REPO}/releases/tag/console-rdp-v{entry['version']}") for entry in HISTORY
        ],
    }


def dated(entry):
    return datetime.fromisoformat(entry["date"]).replace(tzinfo=timezone.utc)


def deb_changelog(suite, version):
    # Both binary packages come from the same source package.
    for item in HISTORY:
        if number(item["version"]) > number(version):
            continue
        yield f"console-rdp ({item['version']}-1.{suite}) {suite}; urgency=medium\n\n"
        for line in item["changes"]:
            yield textwrap.fill(line, width=79, initial_indent="  * ", subsequent_indent="    ") + "\n"
        yield f"\n -- {CONTACT}  {format_datetime(dated(item))}\n\n"


def rpm_changelog():
    for item in HISTORY:
        yield f"* {dated(item):%a %b %d %Y} {CONTACT} - {item['version']}-1\n"
        for line in item["changes"]:
            yield "- " + line.replace("%", "%%") + "\n"
        yield "\n"


def render(kind):
    """Fill native templates without evaluating metadata as shell commands."""
    import shlex

    core, web = PACKAGES[CORE], PACKAGES[WEB]
    values = {
        "CONTACT": CONTACT,
        "VENDOR": CATALOG["maintainer"]["name"],
        "BUGS": REPO + "/issues",
        "X11_SUMMARY": CATALOG["backends"]["console-rdp-x11"],
        "WAYLAND_SUMMARY": CATALOG["backends"]["console-rdp-wayland"],
    }
    for prefix, info in (("CORE", core), ("WEB", web)):
        for field in ("summary", "license", "homepage"):
            values[prefix + "_" + field.upper()] = info[field]
        values[prefix + "_DESCRIPTION"] = "\n\n".join(textwrap.fill(p, 78) for p in info["paragraphs"])
    if kind == "rpm":
        source = BASE / "console-rdp.spec"
        values = {k: v.replace("%", "%%") for k, v in values.items()}
        values["CHANGELOG"] = "".join(rpm_changelog()).rstrip()
    else:
        source = BASE / "arch/PKGBUILD"
        values = {k: shlex.quote(v) for k, v in values.items()}
    return re.sub(r"@([A-Z0-9_]+)@", lambda m: values.get(m[1], m[0]), source.read_text())


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(data, str):
        data = data.encode()
    if path.suffix == ".gz":
        data = gzip.compress(data, mtime=0)
    path.write_bytes(data)
    path.chmod(0o644)


def markdown(path):
    # Links inside the installed README must still resolve outside the checkout.
    base = f"{REPO}/blob/{TAG}/{path}"
    source = (ROOT / path).read_text()
    return re.sub(r"(\]\()((?!#)[^ )\n]+)(?=\))", lambda m: m[1] + urljoin(base, m[2]), source)


def stage(kind, name, prefix):
    info = package(name)
    share = Path(prefix) / "share"
    doc = share / "doc" / name
    releases = history(name)
    write(doc / "README.md", markdown(info["readme"]))
    write(
        doc / "CHANGELOG.md",
        "\n\n".join(
            markdown(f"docs/console-rdp/releases/console-rdp-v{item['version']}.md").strip()
            for item in releases
        )
        + "\n",
    )
    write(doc / "update.json", json.dumps(update(), indent=2) + "\n")
    write(share / "metainfo" / (info["id"] + ".metainfo.xml"), appstream.render(info, releases))
    if name == CORE:
        write(Path(prefix) / "lib/console-rdp/VERSION", VERSION + "\n")
    for command in info["commands"]:
        for shell, dest, filename in (
            ("bash", "bash-completion/completions", command),
            ("zsh", "zsh/vendor-completions" if kind == "deb" else "zsh/site-functions", "_" + command),
            ("fish", "fish/vendor_completions.d", command + ".fish"),
        ):
            write(share / dest / filename, (BASE / "completions" / shell / filename).read_bytes())
    manuals = [cmd + ".1" for cmd in info["commands"]]
    if name == CORE:
        manuals.append("console-rdp.conf.5")
    for page in manuals:
        filename = page + ".gz" if kind == "deb" else page
        write(share / "man" / ("man" + page[-1]) / filename, (DOCS / "man" / page).read_bytes())
    # Mark license files separately so RPM installations with nodocs keep them.
    if kind in ("rpm", "arch"):
        licenses = share / "licenses" / name
        for file in doc.iterdir():
            if file.name.startswith(("LICENSE", "NOTICE", "GPL-", "LGPL-")):
                write(licenses / file.name, file.read_bytes())
        if name == WEB:
            shutil.copytree(doc / "licenses", licenses / "licenses", dirs_exist_ok=True)


def deb(name, root, suite, arch, deps):
    version = f"{VERSION}-1.{suite}"
    info = PACKAGES[name]
    doc = root / "usr/share/doc" / name
    write(doc / "changelog.gz", "".join(deb_changelog(suite, VERSION)).rstrip() + "\n")
    files = sorted((root / "usr").rglob("*"))
    # Debian Policy counts distinct regular files and symlinks in rounded KiB,
    # plus one KiB per directory. No hard links are staged.
    size = sum(
        (p.lstat().st_size + 1023) // 1024 if p.is_symlink() or p.is_file() else 1
        for p in [root / "usr", *files]
    )
    write(
        root / "DEBIAN/md5sums",
        "".join(
            f"{hashlib.md5(p.read_bytes(), usedforsecurity=False).hexdigest()}  {p.relative_to(root)}\n"
            for p in files
            if p.is_file() and not p.is_symlink()
        ),
    )
    fields = {"Package": name, "Version": version, "Architecture": arch, "Installed-Size": size}
    if name == WEB:
        fields["Source"] = CORE
    fields.update(
        {
            "Section": "net",
            "Priority": "optional",
            "Maintainer": CONTACT,
            "Homepage": info["homepage"],
            "Bugs": REPO + "/issues",
            "Vcs-Browser": REPO,
            "Vcs-Git": REPO + ".git -b x11-console",
            "X-License": info["license"],
            "X-Release-Notes": RELEASE,
            "Depends": deps,
        }
    )
    if name == CORE:
        fields["Recommends"] = "python3-gi, gir1.2-glib-2.0, zenity"
    fields["Description"] = (
        info["summary"]
        + "\n "
        + "\n .\n ".join(textwrap.fill(p, 78, subsequent_indent=" ") for p in info["paragraphs"])
    )
    return "".join(f"{key}: {value}\n" for key, value in fields.items())


def main(action, *args):
    if HISTORY[0]["version"] != VERSION:
        raise SystemExit("Add the current release to packaging/console-rdp/history.json")
    if action == "stage":
        stage(*args)
    elif action == "update":
        write(Path(args[0]), json.dumps(update(), indent=2) + "\n")
    elif action == "deb":
        name, root, suite, arch, deps = args
        control = deb(name, Path(root), suite, arch, deps)
        write(Path(root) / "DEBIAN/control", control)
    elif action == "contact":
        print(CONTACT)
    elif action == "source":
        print("Source: console-rdp\nSection: net\nPriority: optional\nMaintainer: " + CONTACT)
        print("\nPackage: console-rdp\nArchitecture: any\nDescription: " + PACKAGES[CORE]["summary"])
    elif action == "changelog":
        print("".join(deb_changelog(*args)).rstrip())
    elif action in ("rpm", "arch"):
        print(render(action), end="")
    else:
        raise SystemExit(f"Unknown metadata action: {action}")


if __name__ == "__main__":
    main(*sys.argv[1:])
