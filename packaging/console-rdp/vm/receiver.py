#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Open an ordinary native GTK window on the guest desktop to observe RDP input."""

from pathlib import Path
import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GLib, Gtk  # noqa: E402

events = Path.home() / "console-vm-events"
events.write_text("started\n")


def log(message):
    with events.open("a") as log_file:
        log_file.write(message + "\n")


def press(widget, event):
    if event.button == 1:
        log("clicked")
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
w.add(Gtk.Label(label="Console RDP test receiver"))
css = Gtk.CssProvider()
css.load_from_data(b"window { background: #239653; }")
Gtk.StyleContext.add_provider_for_screen(
    Gdk.Screen.get_default(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
)
w.fullscreen()
w.show_all()
w.present()
GLib.timeout_add_seconds(600, Gtk.main_quit)
Gtk.main()
