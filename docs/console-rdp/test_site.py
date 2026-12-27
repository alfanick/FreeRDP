#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check Pages sources and local docs. Optionally also check a built Pages directory."""

from html.parser import HTMLParser
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import urlsplit
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[2]
DOCS = ROOT / "docs/console-rdp"
REPO = "https://github.com/alfanick/FreeRDP/"
COMMAND = "curl -fsSL https://alfanick.github.io/FreeRDP/setup.sh | bash"


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def check_link(page, url):
    local = REPO + "blob/x11-console/"
    link = urlsplit(url)
    if url.startswith(local):
        target = ROOT / url[len(local) :].split("#")[0]
    elif link.scheme:
        require(link.scheme == "https", f"{page}: expected an HTTPS link, got {url}")
        return
    elif link.path:
        target = (page.parent / link.path).resolve()
    else:
        target = page
    require(target.exists(), f"{page}: missing link target {target}")
    if link.fragment and target.suffix == ".md":
        headings = re.findall(r"^#+ (.+)$", target.read_text(), re.M)
        slugs = [re.sub(r"[^\w -]", "", h.lower()).replace(" ", "-") for h in headings]
        require(link.fragment in slugs, f"{page}: invalid section {url}")


class Page(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = set()
        self.urls = []

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if "id" in values:
            name = values["id"]
            require(name not in self.ids, f"Duplicate ID {name}")
            self.ids.add(name)
        if tag == "img":
            require("alt" in values, f"Missing image alternative on {values}")
        for key in ("src", "href"):
            if key in values:
                self.urls.append(values[key])


def check_site(folder, source=False):
    path = folder / "index.html"
    html = path.read_text()
    parser = Page()
    parser.feed(html)
    parser.close()
    for url in parser.urls:
        if url.startswith("#"):
            require(url[1:] in parser.ids, f"Missing section {url}")
        elif source and url in ("setup.sh", "signing-key.asc"):
            continue  # supplied by release assembly
        else:
            check_link(path, url)
    require(f"<code>{COMMAND}</code>" in html, f"Wrong install command in {path}")
    for svg in folder.rglob("*.svg"):
        ElementTree.parse(svg)
    css = (folder / "site.css").read_text()
    for asset in re.findall(r'url\("([^"]+)"\)', css):
        check_link(path, asset)
    for name in ("OFL.txt", "CREDITS.txt", "GPT-Printer-MIT.txt"):
        require((folder / "assets" / name).is_file(), f"Missing credit {name}")
    credits = (folder / "assets/CREDITS.txt").read_text()
    for logo, label in (("archlinux", "Arch Linux"), ("omarchy", "Omarchy"), ("nixos", "NixOS")):
        require(f"assets/{logo}.svg" in parser.urls and label in credits, f"Missing logo or credit for {label}")
    require({"security", "desktops", "packages"} <= parser.ids, "Missing FAQ section")
    require("adaptive" in parser.ids and "priority.svg" in parser.urls,
            "Missing adaptive graphics illustration")
    mobile = re.search(r'<h3 id="mobile">.*?</h3>\s*<p>(.*?)</p>', html, re.S)
    require(mobile and "adaptive-graphics.md#what-changes-on-a-mobile-connection" in mobile[1]
            and "adaptive-results.md" in mobile[1], "Missing mobile guide or network results")
    require("Raspberry Pi is a trademark of Raspberry Pi Ltd" in credits, "Missing Raspberry Pi credit")
    require(REPO + "blob/x11-console/docs/console-rdp/raspberry-pi.md" in parser.urls
            and "assets/processor.svg" in parser.urls, "Missing Raspberry Pi OS guide or logo")
    require(all(term not in html.lower() for term in ("labwc", "raspi-config", "emulated arm64")),
            "Keep Raspberry Pi OS session details in the dedicated guide")
    require("reliable RDP-UDP" in html and "TLS 1.2" in html and "NLA" in html, "Missing channel security guidance")
    if source:
        require(
            set(re.findall("@[A-Z_]+@", html)) == {"@VERSION@", "@FINGERPRINT@"},
            "Unexpected or missing Pages template tokens",
        )
    else:
        require(not re.search("@[A-Z_]+@", html), "Unresolved token in published HTML")
        installer = (folder / "setup.sh").read_text()
        fp = re.search(r"readonly fingerprint=([A-F0-9]{40})", installer)
        version = re.search(r"readonly version=([0-9.]+)", installer)
        require(
            fp and fp[1] in html, "Released bootstrap and website fingerprints differ"
        )
        require(
            version and REPO + "releases/tag/console-rdp-v" + version[1] in html,
            "Released bootstrap and website versions differ",
        )


def main():
    check_site(ROOT / "web", source=True)
    bootstrap = (ROOT / "setup.sh").read_text()
    version = (ROOT / "packaging/console-rdp/VERSION").read_text().strip()
    release = DOCS / "releases" / f"console-rdp-v{version}.md"
    require(release.is_file(), f"Missing release notes for {version}")
    require(release.read_text().startswith(f"# Console RDP {version}\n"), "Release heading mismatch")
    require(f"({release.relative_to(ROOT)})" in (ROOT / "README.md").read_text(), "README release link mismatch")
    require(f"readonly version={version}\n" in bootstrap, "Installer version mismatch")
    require(f"version={version}" in (DOCS / "repositories.md").read_text().splitlines(),
            "Verification example version mismatch")
    require(f'github:alfanick/FreeRDP/console-rdp-v{version}"' in (ROOT / "nix/README.md").read_text(),
            "NixOS example version mismatch")
    _, revision = (ROOT / "packaging/console-rdp/UPSTREAM").read_text().split()
    # Historical release notes keep the upstream revision they were built from.
    for page in (
        ROOT / "README.md",
        DOCS / "compare.md",
        DOCS / "maintainers.md",
        release,
        ROOT / "web/index.html",
    ):
        pins = re.findall(
            r"github\.com/FreeRDP/FreeRDP/(?:tree|blob)/([0-9a-f]{40})",
            page.read_text(),
        )
        require(set(pins) == {revision}, f"{page}: check the upstream reference")
    fingerprint = re.search(r"readonly fingerprint=([A-F0-9]{40})", bootstrap)
    require(
        fingerprint and fingerprint[1] in (DOCS / "repositories.md").read_text(),
        "Installer pin missing from verification guide",
    )
    pi = (DOCS / "raspberry-pi.md").read_text()
    require(all(term in pi for term in ("dpkg --print-architecture", "arm64", "X11", "labwc", "QEMU")),
            "Missing Pi architecture, desktop or emulation information")
    for page in [ROOT / "README.md", *DOCS.rglob("*.md")]:
        content = page.read_text()
        if page.name in ("README.md", "install.md", "raspberry-pi.md"):
            require(COMMAND in content, f"{page}: install command missing")
        if page.name in ("README.md", "install.md"):
            require("raspberry-pi.md)" in content, f"{page}: missing Pi guide link")
        for url in re.findall(r"\]\(([^ )]+)\)", content):
            if page == release:
                # Resolve links to this tag against the checkout before publication.
                url = url.replace(REPO + f"blob/console-rdp-v{version}/", REPO + "blob/x11-console/", 1)
            check_link(page, url)
        for script in re.findall(r"```(?:bash|sh)\n(.+?)```", content, re.S):
            subprocess.run(["bash", "-n"], input=script, text=True, check=True)
    if len(sys.argv) > 1:
        check_site(Path(sys.argv[1]))
    print("Console RDP website, guides, links and shell examples OK")


if __name__ == "__main__":
    main()
