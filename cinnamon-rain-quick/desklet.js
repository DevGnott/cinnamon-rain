// Quick settings for the cinnamon-rain extension.
// Writes the extension's settings file, then tells the running extension to
// re-read it (XletSettings.remoteUpdate). setValue() would not fire its callbacks.
const Desklet = imports.ui.desklet;
const St = imports.gi.St;
const GLib = imports.gi.GLib;
const Gio = imports.gi.Gio;
const Util = imports.misc.util;
const Main = imports.ui.main;
const Clutter = imports.gi.Clutter;

const EXT = "cinnamon-rain";
const PATH = GLib.get_user_config_dir() + "/cinnamon/spices/" + EXT + "/" + EXT + ".json";

class QuickDesklet extends Desklet.Desklet {
    constructor(metadata, id) {
        super(metadata, id);
        this._data = {};
        this._timers = {};

        this._box = new St.BoxLayout({ vertical: true, style_class: "mrq-box" });

        let header = new St.BoxLayout({ style_class: "mrq-header" });
        header.add_child(new St.Label({ text: "Wetter", style_class: "mrq-title", x_expand: true }));
        this._hint = new St.Label({ text: "", style_class: "mrq-hint" });
        header.add_child(this._hint);
        let gear = new St.Button({ style_class: "mrq-gear", child: new St.Icon({ icon_name: "emblem-system-symbolic", icon_size: 14 }) });
        gear.connect("clicked", () => Util.spawnCommandLine("xlet-settings extension " + EXT));
        header.add_child(gear);
        this._box.add_child(header);

        let row = new St.BoxLayout({ style_class: "mrq-toggles" });
        this._on = this._toggle(row, "media-playback-start-symbolic", "An", () => this._write("active", !this._v("active")));
        this._snd = this._toggle(row, "audio-volume-high-symbolic", "Sound", () => this._write("sound-on", !this._v("sound-on")));
        this._top = this._toggle(row, "view-restore-symbolic", "Oben", () => this._write("layer", this._v("layer") === "above" ? "desktop" : "above"));
        // weather: rain always -> random -> dry -> ...
        this._wx = this._toggle(row, "weather-showers-symbolic", "Immer", () => {
            let next = { on: "random", random: "off", off: "on" };
            this._write("weather", next[this._v("weather")] || "on");
        });
        this._box.add_child(row);

        this._strength = this._slider("Menge", () => "rain-strength");
        this._fog = this._slider("Beschlag", () => "fog");
        this._vol = this._slider("Lautstärke", () => "sound-master");
        // wind: middle = calm, left/right = direction and strength
        this._wind = this._slider("Wind", () => "wind", {
            centered: true,
            fmt: x => {
                let v = Math.round((x * 2 - 1) * 100);
                return v === 0 ? "still" : v < 0 ? "← " + -v : v + " →";
            },
        });

        this._thunder = new St.Button({ style_class: "mrq-thunder", label: "⚡  Gewitter jetzt", x_expand: true });
        this._thunder.connect("clicked", () => this._write("thunder-now", (this._v("thunder-now") || 0) + 1));
        this._box.add_child(this._thunder);

        this.setContent(this._box);

        this._read();
        try {
            this._monitor = Gio.File.new_for_path(PATH).monitor_file(Gio.FileMonitorFlags.NONE, null);
            this._monitor.connect("changed", () => this._later("read", 200, () => this._read()));
        } catch (e) {
            global.logError(e);
        }
    }

    _toggle(row, icon, text, onClick) {
        let box = new St.BoxLayout({ vertical: true, style_class: "mrq-toggle-inner" });
        let ic = new St.Icon({ icon_name: icon, icon_size: 16 });
        let lb = new St.Label({ text: text, style_class: "mrq-toggle-label" });
        box.add_child(ic);
        box.add_child(lb);
        let btn = new St.Button({ style_class: "mrq-toggle", child: box, x_expand: true });
        btn.connect("clicked", onClick);
        row.add_child(btn);
        return { btn, ic, lb };
    }

    _slider(title, keyFn, opt = {}) {
        let row = new St.BoxLayout({ style_class: "mrq-slider-row" });
        row.add_child(new St.Label({ text: title, style_class: "mrq-slider-label" }));
        let pct = new St.Label({ text: "", style_class: "mrq-slider-value" });
        let fmt = opt.fmt || (x => Math.round(x * 100) + "%");
        let s = { row, pct, keyFn, fmt, dragging: false };
        s.sl = this._bar(value => {
            if (opt.centered && Math.abs(value - 0.5) < 0.04)
                value = 0.5;   // snaps to calm
            pct.text = fmt(value);
            let key = keyFn();
            this._later("w-" + title, 250, () => this._write(key, this._fromNorm(key, value)));
        }, s, !!opt.centered);
        row.add_child(s.sl.actor);
        row.add_child(pct);
        this._box.add_child(row);
        return s;
    }

    // Own bar instead of imports.ui.slider: that one grabs the pointer, which
    // fights the desklet's drag-to-move, so the knob got stuck to the mouse.
    // Click/drag inside the bar or use the scroll wheel; no grab, nothing to stick.
    _bar(onChange, state, centered) {
        let sc = global.ui_scale || 1;
        let W = 100 * sc, H = 18 * sc, TH = 4 * sc, K = 12 * sc;
        let actor = new St.Widget({ reactive: true, width: W, height: H, x_expand: true });
        let track = new St.Widget({ style_class: "mrq-track", width: W, height: TH, y: (H - TH) / 2 });
        let fill = new St.Widget({ style_class: "mrq-fill", height: TH, y: (H - TH) / 2 });
        let knob = new St.Widget({ style_class: "mrq-knob", width: K, height: K, y: (H - K) / 2 });
        actor.add_child(track);
        actor.add_child(fill);
        actor.add_child(knob);
        let bar = { actor, value: 0 };
        bar.setValue = v => {
            bar.value = Math.max(0, Math.min(1, v));
            if (centered) {   // fill grows from the middle to either side
                fill.x = Math.min(bar.value, 0.5) * W;
                fill.width = Math.max(1, Math.abs(bar.value - 0.5) * W);
            } else
                fill.width = Math.max(1, bar.value * W);
            knob.x = bar.value * (W - K);
        };
        let fromEvent = ev => {
            let [x, y] = ev.get_coords();
            let [ok, lx] = actor.transform_stage_point(x, y);
            bar.setValue(ok ? (lx - K / 2) / (W - K) : bar.value);
            onChange(bar.value);
        };
        actor.connect("button-press-event", (a, ev) => {
            state.dragging = true;
            fromEvent(ev);
            return Clutter.EVENT_STOP;   // don't start moving the desklet
        });
        actor.connect("motion-event", (a, ev) => {
            if (state.dragging && (ev.get_state() & Clutter.ModifierType.BUTTON1_MASK))
                fromEvent(ev);
            else
                state.dragging = false;
            return Clutter.EVENT_STOP;
        });
        let stop = () => { state.dragging = false; return Clutter.EVENT_STOP; };
        actor.connect("button-release-event", stop);
        actor.connect("leave-event", () => { state.dragging = false; return Clutter.EVENT_PROPAGATE; });
        actor.connect("scroll-event", (a, ev) => {
            let dir = ev.get_scroll_direction();
            let step = dir === Clutter.ScrollDirection.UP ? 0.05 : dir === Clutter.ScrollDirection.DOWN ? -0.05 : 0;
            if (step) {
                bar.setValue(bar.value + step);
                onChange(bar.value);
            }
            return Clutter.EVENT_STOP;
        });
        return bar;
    }

    // slider 0..1 <-> the key's real range from the settings file
    _range(key) {
        let d = this._data[key] || {};
        return [d.min !== undefined ? d.min : 0, d.max !== undefined ? d.max : 1];
    }
    _fromNorm(key, x) {
        let [a, b] = this._range(key);
        return Math.round((a + (b - a) * x) * 100) / 100;
    }
    _toNorm(key, v) {
        let [a, b] = this._range(key);
        return b > a ? Math.max(0, Math.min(1, (v - a) / (b - a))) : 0;
    }

    _v(key) {
        return this._data[key] ? this._data[key].value : undefined;
    }

    _read() {
        try {
            let [ok, bytes] = GLib.file_get_contents(PATH);
            if (ok)
                this._data = JSON.parse(new TextDecoder().decode(bytes));
        } catch (e) {
            global.logError(e);
        }
        this._refresh();
    }

    _write(key, value) {
        if (!this._data[key])
            return;
        this._data[key].value = value;
        try {
            GLib.file_set_contents(PATH, JSON.stringify(this._data, null, 4));
            let ext = Main.settingsManager.uuids[EXT];
            if (ext && ext[EXT])
                ext[EXT].remoteUpdate(key, null);
        } catch (e) {
            global.logError(e);
        }
        this._refresh();
    }

    _refresh() {
        this._refreshing = true;
        let mark = (t, on) => on ? t.btn.add_style_pseudo_class("checked") : t.btn.remove_style_pseudo_class("checked");
        mark(this._on, this._v("active"));
        mark(this._snd, this._v("sound-on"));
        this._snd.ic.icon_name = this._v("sound-on") ? "audio-volume-high-symbolic" : "audio-volume-muted-symbolic";
        mark(this._top, this._v("layer") === "above");
        let wx = this._v("weather") || "on";
        mark(this._wx, wx !== "off");
        this._wx.ic.icon_name = { on: "weather-showers-symbolic", random: "weather-few-clouds-symbolic", off: "weather-clear-symbolic" }[wx];
        this._wx.lb.text = { on: "Immer", random: "Zufall", off: "Trocken" }[wx];

        // only what applies to the current effect
        this._vol.row.visible = !!this._v("sound-on");
        this._thunder.visible = !!this._v("sound-on") && !!this._v("sound-thunder");

        for (let s of [this._strength, this._fog, this._vol, this._wind]) {
            if (s.dragging)
                continue;
            let key = s.keyFn();
            let x = this._toNorm(key, this._v(key) || 0);
            s.sl.setValue(x);
            s.pct.text = s.fmt(x);
        }

        let loaded = Main.settingsManager.uuids[EXT];
        this._hint.text = loaded ? "" : "Erweiterung aus ";
        this._refreshing = false;
    }

    _later(name, ms, fn) {
        if (this._timers[name])
            GLib.source_remove(this._timers[name]);
        this._timers[name] = GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
            this._timers[name] = 0;
            fn();
            return GLib.SOURCE_REMOVE;
        });
    }

    on_desklet_removed() {
        if (this._monitor)
            this._monitor.cancel();
        for (let k in this._timers)
            if (this._timers[k])
                GLib.source_remove(this._timers[k]);
        this._timers = {};
    }
}

function main(metadata, id) {
    return new QuickDesklet(metadata, id);
}
