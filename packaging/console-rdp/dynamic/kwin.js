// SPDX-License-Identifier: GPL-3.0-or-later
// This script is loaded for one call, then unloaded by the desktop helper.
(function () {
    "use strict";
    const bus = "io.github.alfanick.ConsoleRDP.Layout";
    const path = "/io/github/alfanick/ConsoleRDP/Layout";
    const mirror = "io.github.alfanick.ConsoleRDP.Mirror";
    const rect = r => [r.x, r.y, r.width, r.height];
    const id = w => w ? String(w.internalId) : "";
    const screen = name => workspace.screens.find(s => s.name === name);
    const area = s => rect(workspace.clientArea(2, s, workspace.currentDesktop));
    const list = () => workspace.stackingOrder.filter(w =>
        (w.normalWindow || w.dialog || w.utility) && !w.deleted &&
        w.resourceClass !== mirror && w.resourceName !== mirror);

    function read(q) {
        const src = screen(q.source);
        const dst = q.virtual ? screen(q.virtual) : null;
        if (!src || (q.virtual && !dst && !q.restore) || src === dst)
            throw Error("Missing output");
        const windows = [];
        for (const w of list()) {
            if (!q.virtual && w.output !== src)
                continue;
            windows.push({id: id(w), output: w.output ? w.output.name : "",
                rect: rect(w.frameGeometry), full: w.fullScreen, min: w.minimized,
                max: Number(w.maximizeMode), desk: w.desktops.map(d => d.id), sticky: w.onAllDesktops});
        }
        // Plasma can recreate the Wayland surfaces when moving its existing
        // desktop and panels. Their KWin window IDs do not survive that move.
        const target = dst && !q.restore ? dst : src;
        const shell = {desktop: false, panels: 0};
        for (const w of workspace.stackingOrder) {
            if (w.deleted || w.output !== target ||
                (w.resourceClass !== "plasmashell" && w.resourceClass !== "org.kde.plasmashell"))
                continue;
            if (w.desktopWindow)
                shell.desktop = true;
            if (w.dock)
                shell.panels++;
        }
        return {ok: true, focus: id(workspace.activeWindow), windows: windows, shell: shell,
            remote: dst ? area(dst) : null, area: area(target)};
    }

    function place(q) {
        const target = screen(q.target);
        if (!target)
            throw Error("Output unavailable");
        const all = new Map();
        for (const w of list())
            all.set(id(w), w);
        for (const saved of q.windows) {
            const w = all.get(saved.id);
            if (!w)
                continue;
            if (w.fullScreen && !saved.full)
                w.fullScreen = false;
            if (w.maximizeMode && !saved.max)
                w.setMaximize(false, false);
            if (w.output !== target)
                workspace.sendClientToScreen(w, target);
            if (q.restore) {
                const desks = workspace.desktops.filter(d => saved.desk.includes(d.id));
                if (saved.sticky)
                    w.onAllDesktops = true;
                else if (desks.length)
                    w.desktops = desks;
            }
            if (!saved.full && !saved.max) {
                // Qt exposes frameGeometry as a live QRectF. Mutating its
                // fields and writing the wrapper back can discard the whole move.
                w.frameGeometry = {
                    x: saved.rect[0], y: saved.rect[1],
                    width: w.resizeable ? saved.rect[2] : w.frameGeometry.width,
                    height: w.resizeable ? saved.rect[3] : w.frameGeometry.height,
                };
            }
            if (saved.max && Number(w.maximizeMode) !== saved.max)
                w.setMaximize(Boolean(saved.max & 1), Boolean(saved.max & 2));
            if (saved.full && !w.fullScreen)
                w.fullScreen = true;
            w.minimized = saved.min;
            if (q.restore && !w.minimized)
                workspace.raiseWindow(w);
        }
        const focus = all.get(q.focus);
        if (focus && !focus.minimized)
            workspace.activeWindow = focus;
        return {ok: true};
    }
    callDBus(bus, path, bus, "Begin", function (command) {
        let result = {ok: false};
        try {
            const q = JSON.parse(command);
            if (q.op === "read")
                result = read(q);
            else if (q.op === "place")
                result = place(q);
        } catch (error) {
            // Avoid printing any client window information to the session log.
        }
        callDBus(bus, path, bus, "Finish", JSON.stringify(result));
    });
})();
