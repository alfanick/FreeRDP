# Console RDP 0.9.0

Drawing with an Apple Pencil or another redirected pen now takes priority
over background motion. X11 requests an early capture after pen input.
On a tiled connection, the server sends changes at the tip and along the
stroke first, even with predictive scheduling off. Whole-frame codecs
cannot prioritize individual tiles.

In a [4K drawing test](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.9.0/docs/console-rdp/adaptive-results.md#pen-drawing-on-a-padded-4k-desktop)
with animation alongside, the FreeRDP viewer's p95 delay fell from 47 to
34 ms. This test used synthetic input and a simulated 2 ms round trip.
Actual iPad latency depends on the drawing app, network and display.

Run `rdpctl watch` while drawing. Look for **pressure varying**, increasing
stroke and tile counts, and the time from server input to capture, frame
submission and client acknowledgement. The optional [Prometheus exporter](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.9.0/telemetry/observability.md#pen-input-and-drawing)
reports these measurements without recording coordinates or pressure values.

The [iPad guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.9.0/docs/console-rdp/ipad.md#check-apple-pencil-in-gimp)
includes optional GIMP presets for an oval ink brush and a pressure-sensitive
eraser. Select each preset with the Pencil tip. GIMP can remember a different
brush for the mouse.

**Upgrading** requires no settings changes. Pen redirection and telemetry
keep their existing settings. Finish transfers and close files on redirected
drives before upgrading the server and any installed Web or desktop backend
packages together. Native upgrades restart active user services. Reconnect
to the same desktop and relaunch any temporary Web shares.

Check that `console-rdp --version` and, if installed, `console-rdp-web --version`
report `0.9.0`.

[Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.9.0/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.9.0/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56) (`3.35.1-dev0`).
