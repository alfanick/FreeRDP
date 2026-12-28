# SPDX-License-Identifier: MIT
"""Render AppStream MetaInfo from the same catalog as the native packages."""

from xml.etree import ElementTree as ET


REPO = "https://github.com/alfanick/FreeRDP"


def render(package, releases) -> bytes:
    """Return one console application's metadata with newest releases first."""
    web = package["name"] == "console-rdp-web"
    component = ET.Element("component", type="console-application")
    ET.SubElement(component, "id").text = package["id"]
    ET.SubElement(component, "metadata_license").text = "MIT"
    ET.SubElement(component, "project_license").text = package["license"]
    ET.SubElement(component, "name").text = "Console RDP Web" if web else "Console RDP"
    ET.SubElement(component, "summary").text = package["summary"]
    developer = ET.SubElement(component, "developer", id="io.github.alfanick")
    ET.SubElement(developer, "name").text = package["maintainer"]["name"]
    ET.SubElement(component, "update_contact").text = package["maintainer"]["email"]
    description = ET.SubElement(component, "description")
    for paragraph in package["paragraphs"]:
        ET.SubElement(description, "p").text = paragraph

    guide = "client/Web/README.md" if web else "docs/console-rdp/install.md"
    for kind, url in (
        ("homepage", package["homepage"]),
        ("help", f"{REPO}/blob/x11-console/{guide}"),
        ("bugtracker", f"{REPO}/issues"),
        ("vcs-browser", REPO),
    ):
        ET.SubElement(component, "url", type=kind).text = url
    categories = ET.SubElement(component, "categories")
    for name in ("Network", "RemoteAccess"):
        ET.SubElement(categories, "category").text = name
    keywords = ET.SubElement(component, "keywords")
    for word in ("FreeRDP", "remote desktop", "X11", "Wayland", "WebRTC" if web else "RDP"):
        ET.SubElement(keywords, "keyword").text = word
    provides = ET.SubElement(component, "provides")
    for binary in package["commands"]:
        ET.SubElement(provides, "binary").text = binary

    history = ET.SubElement(component, "releases")
    for record in releases:
        version = record["version"]
        release = ET.SubElement(history, "release", type="stable", version=version, date=record["date"])
        ET.SubElement(release, "url", type="details").text = f"{REPO}/releases/tag/console-rdp-v{version}"
        changes = ET.SubElement(ET.SubElement(release, "description"), "ul")
        for change in record["changes"]:
            ET.SubElement(changes, "li").text = change
    ET.indent(component)
    return ET.tostring(component, encoding="utf-8", xml_declaration=True) + b"\n"
