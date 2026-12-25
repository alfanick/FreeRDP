// SPDX-License-Identifier: GPL-3.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Meta from 'gi://Meta';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const bus = 'io.github.alfanick.ConsoleRDP.Layout';
const path = '/io/github/alfanick/ConsoleRDP/Layout';
const mirror = 'io.github.alfanick.ConsoleRDP.Mirror';
const rect = r => [r.x, r.y, r.width, r.height];
const id = w => w ? String(w.get_stable_sequence()) : '';
const flags = w => w.get_maximize_flags?.() ?? w.get_maximized();

function monitor(name) {
    const manager = global.backend.get_monitor_manager?.() ?? Meta.MonitorManager.get();
    return manager.get_monitor_for_connector(name);
}

function list() {
    const types = [Meta.WindowType.NORMAL, Meta.WindowType.DIALOG, Meta.WindowType.MODAL_DIALOG,
        Meta.WindowType.UTILITY];
    const windows = global.get_window_actors().map(actor => actor.meta_window).filter(w =>
        w && types.includes(w.get_window_type()) && !w.is_override_redirect() &&
        w.get_wm_class() !== mirror && w.get_gtk_application_id() !== mirror);
    return global.display.sort_windows_by_stacking(windows);
}

function read(q, primaryOnly) {
    const physical = monitor(q.source);
    const virtual = q.virtual ? monitor(q.virtual) : -1;
    if (physical < 0 || (q.virtual && !q.restore && virtual < 0) || physical === virtual)
        throw Error('Display unavailable');
    const active = global.workspace_manager.get_active_workspace();
    const area = i => rect(active.get_work_area_for_monitor(i));
    const remote = virtual < 0 ? null : area(virtual);
    const windows = [];
    for (const w of list()) {
        const idx = w.get_monitor();
        if (idx < 0 || (!q.virtual && idx !== physical))
            continue;
        // On a primary-only setup every secondary window is automatically
        // sticky. Moving inactive workspaces here would expose their contents
        // and allow the empty original workspaces to be deleted by Shell.
        if (!q.virtual && primaryOnly && !w.located_on_workspace(active))
            continue;
        windows.push({
            id: id(w), rect: rect(w.get_frame_rect()), min: w.minimized,
            max: flags(w), full: w.is_fullscreen(), sticky: w.is_on_all_workspaces(),
            desk: w.get_workspace()?.index() ?? -1,
            output: idx === physical ? q.source : idx === virtual ? q.virtual : '',
        });
    }
    return {ok: true, focus: id(global.display.focus_window), windows, remote,
        area: q.restore || !remote ? area(physical) : remote};
}

function place(q) {
    const idx = monitor(q.target);
    if (idx < 0)
        throw Error('Output unavailable');
    const all = new Map(list().map(w => [id(w), w]));
    for (const saved of q.windows) {
        const w = all.get(saved.id);
        if (!w)
            continue;
        if (w.is_fullscreen() && !saved.full)
            w.unmake_fullscreen();
        if (flags(w) && flags(w) !== saved.max) {
            if (w.set_unmaximize_flags)
                w.set_unmaximize_flags(Meta.MaximizeFlags.BOTH);
            else
                w.unmaximize(Meta.MaximizeFlags.BOTH);
        }
        if (w.get_monitor() !== idx)
            w.move_to_monitor(idx);
        // New windows may have been marked sticky by the virtual output.
        // Let Mutter pick their natural workspace on the physical monitor.
        if (q.restore && saved.output === q.target) {
            if (saved.sticky !== w.is_on_all_workspaces())
                saved.sticky ? w.stick() : w.unstick();
            if (!saved.sticky && saved.desk >= 0 && saved.desk < global.workspace_manager.n_workspaces)
                w.change_workspace_by_index(saved.desk, false);
        }
        if (!saved.full && !saved.max) {
            const [x, y, width, height] = saved.rect;
            if (w.allows_resize())
                w.move_resize_frame(false, x, y, width, height);
            else if (w.allows_move())
                w.move_frame(false, x, y);
        }
        if (saved.max && flags(w) !== saved.max) {
            if (w.set_maximize_flags)
                w.set_maximize_flags(saved.max);
            else
                w.maximize(saved.max);
        }
        if (saved.full && !w.is_fullscreen())
            w.make_fullscreen();
        if (saved.min !== w.minimized)
            saved.min ? w.minimize() : w.unminimize();
        if (q.restore && !saved.min)
            w.raise();
    }
    const focus = all.get(q.focus);
    if (focus && !focus.minimized)
        Main.activateWindow(focus);
    return {ok: true};
}

export default class ConsoleRdp extends Extension {
    enable() {
        this._prefs = new Gio.Settings({schema_id: 'org.gnome.mutter'});
        this._cancel = new Gio.Cancellable();
        this._watch = Gio.bus_watch_name(Gio.BusType.SESSION, bus, Gio.BusNameWatcherFlags.NONE,
            (conn, name, owner) => this._request(conn, owner, this._cancel), null);
    }

    _request(conn, owner, cancel) {
        // Use the private runtime file to authenticate the one-shot helper
        // before returning window geometry or accepting any layout changes.
        let cookie;
        try {
            const file = GLib.get_user_runtime_dir() + '/console-rdp-windows/request';
            cookie = JSON.parse(new TextDecoder().decode(GLib.file_get_contents(file)[1]));
            if (cookie.owner !== owner)
                return;
        } catch {
            return;
        }
        conn.call(owner, path, bus, 'Begin', null, new GLib.VariantType('(s)'),
            Gio.DBusCallFlags.NO_AUTO_START, 1500, cancel, (connection, result) => {
                let response = {ok: false};
                try {
                    const q = JSON.parse(connection.call_finish(result).deepUnpack()[0]);
                    if (cancel.is_cancelled() || Main.sessionMode.isLocked || Main.sessionMode.isGreeter ||
                        q.nonce !== cookie.nonce)
                        return;
                    if (q.op === 'read')
                        response = read(q, this._prefs.get_boolean('workspaces-only-on-primary'));
                    else if (q.op === 'place')
                        response = place(q);
                } catch {
                    // The server will roll back if a window disappeared during placement.
                }
                if (!cancel.is_cancelled())
                    connection.call(owner, path, bus, 'Finish', new GLib.Variant('(s)', [JSON.stringify(response)]),
                        null, Gio.DBusCallFlags.NO_AUTO_START, 1500, cancel, null);
            });
    }

    disable() {
        Gio.bus_unwatch_name(this._watch);
        this._cancel.cancel();
        this._cancel = null;
        this._prefs = null;
    }
}
