#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Open an ordinary native GTK window on the guest desktop to observe RDP input."""

from pathlib import Path
import sys
import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GLib, Gtk  # noqa: E402

events = Path.home() / "console-vm-events"
events.write_text("started\n")
rotation = "--rotation" in sys.argv


def log(message):
    with events.open("a") as log_file:
        log_file.write(message + "\n")


def press(widget, event):
    if event.button == 1:
        log(f"clicked {round(event.x)} {round(event.y)}" if rotation else "clicked")
        return rotation
    return False


def key(widget, event):
    # Only the test marker is recorded.
    if event.keyval == Gdk.KEY_j:
        log("typed")
    return False


w = Gtk.Window(title="Console RDP test receiver")
w.set_default_size(890, 580)
w.connect("destroy", Gtk.main_quit)
w.add_events(Gdk.EventMask.BUTTON_PRESS_MASK)
w.connect("button-press-event", press)
w.connect("key-press-event", key)
css = Gtk.CssProvider()
if rotation:
    # Native GTK widgets avoid a Cairo dependency in the desktop guests.
    overlay = Gtk.Overlay()
    overlay.add(Gtk.Box())
    start, end, center = Gtk.Align.START, Gtk.Align.END, Gtk.Align.CENTER
    for name, x, y in (("red", start, start), ("green", end, start), ("blue", start, end),
                       ("yellow", end, end), ("circle", center, center)):
        mark = Gtk.Label()
        mark.set_name(name)
        mark.set_halign(x)
        mark.set_valign(y)
        mark.set_margin_start(32)
        mark.set_margin_end(32)
        mark.set_margin_top(32)
        mark.set_margin_bottom(32)
        size = 224 if name == "circle" else 64
        mark.set_size_request(size, size)
        overlay.add_overlay(mark)
    w.add(overlay)
    css.load_from_data(b"""
        window { background: black; }
        #red { background: #f00; }
        #green { background: #0f0; }
        #blue { background: #00f; }
        #yellow { background: #ff0; }
        #circle { background: white; border-radius: 50%; }
    """)
else:
    w.add(Gtk.Label(label="Console RDP test receiver"))
    css.load_from_data(b"window { background: #239653; }")
Gtk.StyleContext.add_provider_for_screen(
    Gdk.Screen.get_default(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
)
w.fullscreen()
w.show_all()
w.present()
GLib.timeout_add_seconds(600, Gtk.main_quit)
Gtk.main()
