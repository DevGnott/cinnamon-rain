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
const Soup = imports.gi.Soup;

const EXT = "cinnamon-rain";
const STATUS = GLib.build_filenamev([GLib.get_user_runtime_dir(), "cinnamon-rain-weather.json"]);
const PATH = GLib.get_user_config_dir() + "/cinnamon/spices/" + EXT + "/" + EXT + ".json";

class QuickDesklet extends Desklet.Desklet {
    constructor(metadata, id) {
        super(metadata, id);
        this._data = {};
        this._timers = {};

        this._box = new St.BoxLayout({ vertical: true, style_class: "mrq-box" });

        // ---- page 1: the weather right now, and what is coming
        this._now = new St.BoxLayout({ vertical: true, style_class: "mrq-page" });
        let top = new St.BoxLayout({ style_class: "mrq-now" });
        this._nowIcon = new St.Icon({ icon_name: "weather-showers-symbolic", icon_size: 44, style_class: "mrq-now-icon" });
        top.add_child(this._nowIcon);
        let tbox = new St.BoxLayout({ vertical: true, x_expand: true, y_align: Clutter.ActorAlign.CENTER });
        this._cond = new St.Label({ text: "…", style_class: "mrq-cond" });
        this._sub = new St.Label({ text: "", style_class: "mrq-sub" });
        tbox.add_child(this._cond);
        tbox.add_child(this._sub);
        top.add_child(tbox);
        let calBtn = new St.Button({ style_class: "mrq-gear", y_align: Clutter.ActorAlign.START,
            child: new St.Icon({ icon_name: "x-office-calendar-symbolic", icon_size: 14 }) });
        calBtn.connect("clicked", () => this._show("cal"));
        top.add_child(calBtn);
        this._now.add_child(top);

        let stats = new St.BoxLayout({ style_class: "mrq-stats" });
        let stat = (label) => {
            let b = new St.BoxLayout({ vertical: true, style_class: "mrq-stat", x_expand: true });
            b.add_child(new St.Label({ text: label, style_class: "mrq-stat-label" }));
            let v = new St.Label({ text: "–", style_class: "mrq-stat-value" });
            let x = new St.Label({ text: "", style_class: "mrq-stat-extra" });
            b.add_child(v);
            b.add_child(x);
            stats.add_child(b);
            return { v, x };
        };
        this._stRain = stat("Regen");
        this._stWind = stat("Wind");
        this._stFog = stat("Beschlag");
        this._now.add_child(stats);

        this._now.add_child(new St.Label({ text: "Prognose", style_class: "mrq-fc-title" }));
        let fc = new St.BoxLayout({ style_class: "mrq-fc" });
        this._fc = [];
        for (let i = 0; i < 5; i++) {
            let col = new St.BoxLayout({ vertical: true, style_class: "mrq-fc-col", x_expand: true });
            let t = new St.Label({ text: "", style_class: "mrq-fc-time" });
            let ic = new St.Icon({ icon_name: "weather-few-clouds-symbolic", icon_size: 18, style_class: "mrq-fc-icon" });
            let v = new St.Label({ text: "", style_class: "mrq-fc-val" });
            col.add_child(t); col.add_child(ic); col.add_child(v);
            fc.add_child(col);
            this._fc.push({ t, ic, v });
        }
        this._now.add_child(fc);

        let open = new St.Button({ style_class: "mrq-open", x_expand: true,
            child: new St.Label({ text: "Wetter einstellen  ›" }) });
        open.connect("clicked", () => this._show("set"));
        this._now.add_child(open);

        // ---- page 2: weather settings
        this._set = new St.BoxLayout({ vertical: true, style_class: "mrq-page" });
        let header = new St.BoxLayout({ style_class: "mrq-header" });
        let back = new St.Button({ style_class: "mrq-gear", child: new St.Icon({ icon_name: "go-previous-symbolic", icon_size: 14 }) });
        back.connect("clicked", () => this._show("now"));
        header.add_child(back);
        header.add_child(new St.Label({ text: "Wetter einstellen", style_class: "mrq-title", x_expand: true, y_align: Clutter.ActorAlign.CENTER }));
        this._hint = new St.Label({ text: "", style_class: "mrq-hint" });
        header.add_child(this._hint);
        let gear = new St.Button({ style_class: "mrq-gear", child: new St.Icon({ icon_name: "emblem-system-symbolic", icon_size: 14 }) });
        gear.connect("clicked", () => Util.spawnCommandLine("xlet-settings extension " + EXT));
        header.add_child(gear);
        this._set.add_child(header);

        let row = new St.BoxLayout({ style_class: "mrq-toggles" });
        this._on = this._toggle(row, "media-playback-start-symbolic", "An", () => this._write("active", !this._v("active")));
        this._snd = this._toggle(row, "audio-volume-high-symbolic", "Sound", () => this._write("sound-on", !this._v("sound-on")));
        this._top = this._toggle(row, "view-restore-symbolic", "Oben", () => this._write("layer", this._v("layer") === "above" ? "desktop" : "above"));
        // weather: rain always -> random -> dry -> ...
        this._wx = this._toggle(row, "weather-showers-symbolic", "Immer", () => {
            let next = { on: "random", random: "off", off: "on" };
            this._write("weather", next[this._v("weather")] || "on");
        });
        // anchor: in random weather, stay near my values (on) or wander freely (off)
        this._anchor = this._toggle(row, "find-location-symbolic", "Anker", () => this._write("weather-anchor", !this._v("weather-anchor")));
        // time of day: follow the clock -> always day -> always night
        this._day = this._toggle(row, "document-open-recent-symbolic", "Uhrzeit", () => {
            let next = { auto: "day", day: "night", night: "auto" };
            this._write("daylight-mode", next[this._v("daylight-mode")] || "day");
        });
        this._set.add_child(row);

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
        this._set.add_child(this._thunder);

        // ---- page 3: real 10-day forecast, hour by hour (open-meteo.com)
        this._cal = new St.BoxLayout({ vertical: true, style_class: "mrq-page" });
        let ch = new St.BoxLayout({ style_class: "mrq-header" });
        let back2 = new St.Button({ style_class: "mrq-gear", child: new St.Icon({ icon_name: "go-previous-symbolic", icon_size: 14 }) });
        back2.connect("clicked", () => this._show("now"));
        ch.add_child(back2);
        ch.add_child(new St.Label({ text: "10 Tage", style_class: "mrq-title", y_align: Clutter.ActorAlign.CENTER }));
        this._calPlace = new St.Label({ text: "", style_class: "mrq-cal-place", x_expand: true, y_align: Clutter.ActorAlign.CENTER });
        ch.add_child(this._calPlace);
        let gear2 = new St.Button({ style_class: "mrq-gear", child: new St.Icon({ icon_name: "emblem-system-symbolic", icon_size: 14 }) });
        gear2.connect("clicked", () => Util.spawnCommandLine("xlet-settings extension " + EXT));
        ch.add_child(gear2);
        this._cal.add_child(ch);

        this._days = [];
        for (let r = 0; r < 2; r++) {
            let row = new St.BoxLayout({ style_class: "mrq-days" });
            for (let i = 0; i < 5; i++) {
                let idx = r * 5 + i;
                let b = new St.BoxLayout({ vertical: true, style_class: "mrq-day-inner" });
                let name = new St.Label({ text: "", style_class: "mrq-day-name" });
                let ic = new St.Icon({ icon_name: "weather-few-clouds-symbolic", icon_size: 16 });
                let temp = new St.Label({ text: "", style_class: "mrq-day-temp" });
                b.add_child(name); b.add_child(ic); b.add_child(temp);
                let btn = new St.Button({ style_class: "mrq-day", child: b, x_expand: true, x_fill: true });
                btn.connect("clicked", () => { this._calDay = idx; this._renderCal(); });
                row.add_child(btn);
                this._days.push({ btn, name, ic, temp });
            }
            this._cal.add_child(row);
        }
        this._calMsg = new St.Label({ text: "", style_class: "mrq-sub" });
        this._cal.add_child(this._calMsg);
        this._hours = [];
        let hbox = new St.BoxLayout({ vertical: true, style_class: "mrq-hours" });
        for (let i = 0; i < 24; i++) {
            let row = new St.BoxLayout({ style_class: "mrq-hour" });
            let t = new St.Label({ text: ("0" + i).slice(-2), style_class: "mrq-hour-time", y_align: Clutter.ActorAlign.CENTER });
            let ic = new St.Icon({ icon_name: "weather-few-clouds-symbolic", icon_size: 16 });
            let temp = new St.Label({ text: "", style_class: "mrq-hour-temp", y_align: Clutter.ActorAlign.CENTER });
            let rain = new St.Label({ text: "", style_class: "mrq-hour-rain", x_expand: true, y_align: Clutter.ActorAlign.CENTER });
            let wind = new St.Label({ text: "", style_class: "mrq-hour-wind", y_align: Clutter.ActorAlign.CENTER });
            for (let a of [t, ic, temp, rain, wind]) row.add_child(a);
            hbox.add_child(row);
            this._hours.push({ row, ic, temp, rain, wind });
        }
        this._hoursSv = new St.ScrollView({ style_class: "mrq-hours-scroll",
            hscrollbar_policy: St.PolicyType.NEVER, vscrollbar_policy: St.PolicyType.AUTOMATIC });
        this._hoursSv.add_actor(hbox);
        this._cal.add_child(this._hoursSv);
        this._calDay = 0;

        this._box.add_child(this._now);
        this._box.add_child(this._set);
        this._box.add_child(this._cal);
        this._show("now");

        // live weather from the extension, every 2 s
        this._status();
        this._statusId = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
            this._status();
            return GLib.SOURCE_CONTINUE;
        });

        this.setContent(this._box);

        this._read();
        try {
            this._monitor = Gio.File.new_for_path(PATH).monitor_file(Gio.FileMonitorFlags.NONE, null);
            this._monitor.connect("changed", () => this._later("read", 200, () => this._read()));
        } catch (e) {
            global.logError(e);
        }
    }

    _show(page) {
        this._now.visible = page === "now";
        this._set.visible = page === "set";
        this._cal.visible = page === "cal";
        if (page === "cal") {
            this._calDay = 0;
            this._forecast();
        }
    }

    // ---- 10-day page: place from the settings -> open-meteo, cached 30 min
    _forecast() {
        let place = (this._v("forecast-place") || "").trim();
        if (!place) {
            this._calState("Ort in den Einstellungen (⚙) eintragen");
            return;
        }
        let f = this._fcData;
        if (f && f.place === place && Date.now() - f.at < 30 * 60e3) {
            this._renderCal();
            return;
        }
        if (this._loading === place)
            return;
        this._loading = place;
        this._calState("Lade Vorhersage …");
        let fail = text => { this._loading = null; this._calState(text); };
        let geo = this._geo && this._geo.place === place ? this._geo : null;
        let withGeo = g => {
            this._geo = g;
            this._get("https://api.open-meteo.com/v1/forecast?latitude=" + g.lat.toFixed(3) + "&longitude=" + g.lon.toFixed(3)
                + "&hourly=temperature_2m,precipitation_probability,precipitation,weather_code,wind_speed_10m,is_day"
                + "&forecast_days=10&timezone=auto", d => {
                this._loading = null;
                if (!d.hourly || !d.hourly.time || d.hourly.time.length < 240)
                    return fail("Keine Vorhersage bekommen");
                this._fcData = { place, at: Date.now(), name: g.name, h: d.hourly };
                this._renderCal();
            }, fail);
        };
        if (geo)
            return withGeo(geo);
        this._get("https://geocoding-api.open-meteo.com/v1/search?count=1&language=de&name=" + encodeURIComponent(place), d => {
            let r = d.results && d.results[0];
            if (!r)
                return fail("Ort nicht gefunden: " + place);
            withGeo({ place, lat: r.latitude, lon: r.longitude, name: r.name });
        }, fail);
    }

    _get(url, ok, fail) {
        if (!this._soup)
            this._soup = new Soup.Session({ timeout: 15, user_agent: "cinnamon-rain" });
        let msg = Soup.Message.new("GET", url);
        this._soup.send_and_read_async(msg, GLib.PRIORITY_DEFAULT, null, (s, res) => {
            let data;
            try {
                let bytes = s.send_and_read_finish(res);
                if (msg.get_status() !== 200)
                    throw new Error("HTTP " + msg.get_status());
                data = JSON.parse(new TextDecoder().decode(bytes.get_data()));
            } catch (e) {
                return fail("Keine Verbindung zu open-meteo.com");
            }
            ok(data);
        });
    }

    // message instead of the table (loading, no place, offline)
    _calState(text) {
        this._calMsg.text = text;
        this._calMsg.visible = true;
        this._hoursSv.visible = false;
        for (let d of this._days) d.btn.visible = false;
        this._calPlace.text = "";
    }

    _renderCal() {
        let f = this._fcData, h = f.h;
        this._calMsg.visible = false;
        this._hoursSv.visible = true;
        this._calPlace.text = f.name;
        const WD = ["So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"];
        let num = x => String(x).replace(".", ",");
        this._days.forEach((d, i) => {
            let s = i * 24, temps = h.temperature_2m.slice(s, s + 24);
            let date = new Date(h.time[s]);
            d.btn.visible = true;
            d.name.text = i === 0 ? "Heute" : WD[date.getDay()] + " " + date.getDate() + ".";
            // the day's icon: the worst weather between 8 and 20 h
            d.ic.icon_name = this._wmo(Math.max(...h.weather_code.slice(s + 8, s + 21)), 1);
            d.temp.text = Math.round(Math.min(...temps)) + "° " + Math.round(Math.max(...temps)) + "°";
            i === this._calDay ? d.btn.add_style_pseudo_class("checked") : d.btn.remove_style_pseudo_class("checked");
        });
        let nowH = new Date().getHours();
        this._hours.forEach((r, i) => {
            let k = this._calDay * 24 + i;
            let mm = h.precipitation[k], p = h.precipitation_probability[k];
            r.ic.icon_name = this._wmo(h.weather_code[k], h.is_day[k]);
            r.temp.text = Math.round(h.temperature_2m[k]) + "°";
            r.rain.text = mm >= 0.05 ? num(mm.toFixed(1)) + " mm · " + p + " %" : p >= 10 ? p + " %" : "–";
            r.wind.text = Math.round(h.wind_speed_10m[k]) + " km/h";
            this._calDay === 0 && i === nowH ? r.row.add_style_pseudo_class("checked") : r.row.remove_style_pseudo_class("checked");
        });
        // today: start at the current hour, other days at 6 h
        let first = this._calDay === 0 ? Math.max(0, nowH - 1) : 6;
        GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
            try {
                let adj = this._hoursSv.get_vscroll_bar().get_adjustment();
                adj.set_value(adj.upper * first / 24);
            } catch (e) {}
            return GLib.SOURCE_REMOVE;
        });
    }

    // WMO weather code -> icon
    _wmo(c, day) {
        if (c >= 95) return "weather-storm-symbolic";
        if ((c >= 71 && c <= 77) || c === 85 || c === 86) return "weather-snow-symbolic";
        if (c >= 80) return "weather-showers-scattered-symbolic";
        if (c >= 61) return "weather-showers-symbolic";
        if (c >= 51) return "weather-showers-scattered-symbolic";
        if (c >= 45) return "weather-fog-symbolic";
        if (c === 3) return "weather-overcast-symbolic";
        if (c >= 1) return day ? "weather-few-clouds-symbolic" : "weather-few-clouds-night-symbolic";
        return day ? "weather-clear-symbolic" : "weather-clear-night-symbolic";
    }

    // ---- weather page
    _status() {
        let st = null;
        try {
            let [ok, bytes] = GLib.file_get_contents(STATUS);
            if (ok) st = JSON.parse(new TextDecoder().decode(bytes));
        } catch (e) {}
        if (!st || !st.active) {
            this._nowIcon.icon_name = "weather-clear-night-symbolic";
            this._cond.text = "Wetter aus";
            this._sub.text = st ? "Effekt ist ausgeschaltet" : "Erweiterung läuft nicht";
            for (let s of [this._stRain, this._stWind, this._stFog]) { s.v.text = "–"; s.x.text = ""; }
            for (let f of this._fc) { f.t.text = ""; f.v.text = ""; f.ic.icon_name = "weather-clear-night-symbolic"; }
            return;
        }
        let soon = st.forecast && st.forecast[0] ? st.forecast[0].rain : 0;
        let [icon, text] = this._condition(st.rain, st.wind, st.storm, st.fog, soon, st.stormComing, st.day, st.sun, st.showers);
        this._nowIcon.icon_name = icon;
        this._cond.text = text;
        let mins = m => m < 1.5 ? "gleich" : "in ca. " + Math.round(m) + " min";
        if (st.bow > 0.3)
            this._sub.text = "Regenbogen!";
        else if (st.stormComing && !(st.storm > 0.3))
            this._sub.text = "Gewitter " + mins(st.stormIn / 60);
        else if (st.showers && st.cell && st.cell.left > 0)
            this._sub.text = "Schauer zieht " + mins(st.cell.left / 60) + " ab";
        else if (st.showers && st.cell && st.cell.next > 0)
            this._sub.text = "Nächster Schauer " + mins(st.cell.next / 60);
        else if (st.mode === "random")
            this._sub.text = st.raining ? "Regen hört " + mins(st.phaseLeft / 60) + " auf" : "Nächster Regen " + mins(st.phaseLeft / 60);
        else
            this._sub.text = st.mode === "off" ? "Regen ausgeschaltet" : "Dauerregen";

        this._stRain.v.text = Math.round(st.rain * 100) + " %";
        this._stRain.x.text = st.rain < 0.02 ? "trocken" : st.rain < 0.45 ? "leicht" : st.rain < 0.75 ? "mittel" : st.rain <= 1 ? "stark" : "extrem";
        this._stWind.v.text = this._windText(st.wind);
        this._stWind.x.text = Math.abs(st.wind) < 0.03 ? "windstill" : "Böen bis " + Math.round(Math.abs(st.wind) * 70 * (1 + 0.7 * st.gusts)) + " km/h";
        this._stFog.v.text = Math.round(st.fog * 100) + " %";
        this._stFog.x.text = st.fog < 0.3 ? "klar" : st.fog < 0.7 ? "beschlagen" : "dicht";

        st.forecast.forEach((f, i) => {
            let c = this._fc[i];
            if (!c) return;
            c.t.text = "+" + f.min + " min";
            c.ic.icon_name = this._condition(f.rain, f.wind, f.storm ? 1 : 0, st.fog, f.rain, false, st.day)[0];
            c.v.text = f.rain < 0.02 ? "–" : Math.round(f.rain * 100) + " %";
        });
    }

    _windText(w) {
        let kmh = Math.round(Math.abs(w) * 70);
        if (kmh < 2) return "0 km/h";
        return (w > 0 ? "→ " : "← ") + kmh + " km/h";
    }

    _condition(rain, wind, storm, fog, soon, coming, day = 1, sun = 0, showers = false) {
        let night = day < 0.3;
        if (storm > 0.3) return ["weather-storm-symbolic", rain > 1.2 ? "Unwetter" : "Gewitter"];
        if (coming && rain < 0.45) return ["weather-overcast-symbolic", "Gewitter zieht auf"];
        if (rain < 0.02) {
            if (soon > 0.05) return ["weather-overcast-symbolic", showers ? "Zwischen den Schauern" : "Regen zieht auf"];
            if (night) return sun > 0.05 || fog < 0.4 ? ["weather-clear-night-symbolic", "Klare Nacht"] : ["weather-few-clouds-night-symbolic", "Nacht, bewölkt"];
            if (sun > 0.55) return ["weather-clear-symbolic", "Sonnig"];
            if (sun > 0.2) return ["weather-few-clouds-symbolic", "Heiter"];
            return ["weather-overcast-symbolic", "Bewölkt"];
        }
        if (showers && rain < 0.7) return ["weather-showers-scattered-symbolic", rain < 0.3 ? "Leichte Schauer" : "Schauer"];
        if (Math.abs(wind) > 0.6 && rain > 0.45) return ["weather-storm-symbolic", "Regensturm"];
        if (rain < 0.2) return ["weather-showers-scattered-symbolic", "Nieselregen"];
        if (rain < 0.45) return ["weather-showers-scattered-symbolic", "Leichter Regen"];
        if (rain < 0.7) return ["weather-showers-symbolic", "Regen"];
        if (rain < 0.88) return ["weather-showers-symbolic", "Starker Regen"];
        return ["weather-storm-symbolic", "Unwetter"];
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
        this._set.add_child(row);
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

        let dm = this._v("daylight-mode") || "auto";
        mark(this._day, dm !== "auto");
        this._day.ic.icon_name = { auto: "document-open-recent-symbolic", day: "weather-clear-symbolic", night: "weather-clear-night-symbolic" }[dm];
        this._day.lb.text = { auto: "Uhrzeit", day: "Tag", night: "Nacht" }[dm];

        // only what applies to the current effect
        this._vol.row.visible = !!this._v("sound-on");
        this._anchor.btn.visible = wx === "random";
        mark(this._anchor, this._v("weather-anchor"));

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
        if (this._cal.visible)   // the place may have changed in the settings
            this._forecast();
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
        if (this._statusId)
            GLib.source_remove(this._statusId);
        this._statusId = 0;
        if (this._monitor)
            this._monitor.cancel();
        for (let k in this._timers)
            if (this._timers[k])
                GLib.source_remove(this._timers[k]);
        this._timers = {};
        if (this._soup)
            this._soup.abort();
    }
}

function main(metadata, id) {
    return new QuickDesklet(metadata, id);
}
