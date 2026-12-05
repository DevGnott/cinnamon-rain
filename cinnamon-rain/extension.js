// Regen am Fenster: rain on a window pane (the rainglass renderer), with
// weather, wind, roofs over windows and rain/thunder sound (rainsound.py).
const Clutter = imports.gi.Clutter;
const GLib = imports.gi.GLib;
const Gio = imports.gi.Gio;
const GObject = imports.gi.GObject;
const Meta = imports.gi.Meta;
const Main = imports.ui.main;
const Settings = imports.ui.settings;

const UUID = "cinnamon-rain";
const SOUND_RETRY_S = 10;
const STORM_RAIN = 1.5;      // 1.5 x the 100 % amount (twice the drops: the curve is steep)
const STORM_LEAD_S = 150;    // clouds arrive this long before the storm's rain

function gauss() { return Math.sqrt(-2 * Math.log(1 - Math.random())) * Math.cos(2 * Math.PI * Math.random()); }
function smooth(a, b, x) { let t = Math.max(0, Math.min(1, (x - a) / (b - a))); return t * t * (3 - 2 * t); }
const STATUS_PATH = GLib.build_filenamev([GLib.get_user_runtime_dir(), "cinnamon-rain-weather.json"]);

var ctl = null;   // var: reachable from Looking Glass for debugging
let extPath = "";

function init(metadata) {
    extPath = metadata.path;
}

function enable() {
    try {
        ctl = new Controller();
        ctl.enable();
    } catch (e) {
        global.logError(e);
    }
}

function disable() {
    if (!ctl)
        return;
    try {
        ctl.disable();
    } catch (e) {
        global.logError(e);
    }
    ctl = null;
}

// Is a fullscreen window open that should pause us? mode: "any" | "games" | "never"
function fullscreenBlocks(mode) {
    if (mode === "never")
        return false;
    for (let a of global.get_window_actors()) {
        let w = a.meta_window;
        if (w && w.is_fullscreen() && (mode === "any" || isGame(w)))
            return true;
    }
    return false;
}

// heuristic: Steam/Proton/Wine/launcher games and Minecraft, not browsers or video players
const GAME_RE = /steam_app|\.exe|wine|proton|gamescope|lutris|heroic|minecraft|retroarch|unity|unreal|godot/;
function isGame(w) {
    let cls = ((w.get_wm_class() || "") + " " + (w.get_wm_class_instance() || "")).toLowerCase();
    if (GAME_RE.test(cls))
        return true;
    try {
        let [ok, b] = GLib.file_get_contents("/proc/" + w.get_pid() + "/cmdline");
        if (ok && /steamapps|proton|wine|\.exe|lutris|heroic|minecraft/.test(new TextDecoder().decode(b).toLowerCase()))
            return true;
    } catch (e) {}
    return false;
}

// ---------------------------------------------------------------------------
class Controller {
    enable() {
        this._effect = null;
        this._rebuildId = 0;
        this._sound = new SoundEngine(this);
        this.settings = new Settings.ExtensionSettings(this, UUID);

        const visual = () => this._rebuild();
        const sound = () => this._sound.update();
        const both = () => { this._rebuild(); this._sound.update(); };
        // the glass shader reads these live, no rebuild needed
        const live = () => { if (this._effect && this._effect.updateParams) this._effect.updateParams(); };

        this.settings.bind("active", "active", both);
        this.settings.bind("effect", "effect", both);
        this.settings.bind("layer", "layer", visual);
        this._live = live;
        this._soundUpd = sound;
        // a change by hand always applies, also in random weather: the
        // wandering value starts over from the new setting
        const mine = key => { if (this._wd) delete this._wd[key]; if (this._wx) this._wx.sent = ""; };
        this.settings.bind("rain-strength", "rainStrength", () => {
            mine("rain");
            // turning the amount during a dry spell means: I want rain now
            let w = this._wx;
            if (w && this.changing && !w.raining) {
                let now = GLib.get_monotonic_time() / 1e6;
                w.raining = true;
                w.spell = 1;
                w.cur = { raining: true, spell: 1 };
                w.curStart = now;
                w.until = now + Math.max(60, this.weatherWet * 60);
                w.next = this._planPhase(false);
            }
            if (w) w.snap = true;
            this._weatherTick(false);
        });
        // weather: rain on/off/random, wind
        this._wx = { raining: true, until: 0, level: 1, target: 1, spell: 1, sent: "", storm: null, mix: 0, dir: 1,
                     cur: null, curStart: 0, gust: 0, sun: 0, bow: 0, bowUntil: 0, lastWet: 0, bowDone: false, light: [1, 0, 0, 0] };
        this.settings.bind("weather", "weather", () => this._weatherTick(true));
        this.settings.bind("weather-dry", "weatherDry", null);
        this.settings.bind("weather-wet", "weatherWet", null);
        this.settings.bind("weather-random", "weatherRandom", null);
        this.settings.bind("weather-anchor", "weatherAnchor", null);
        this.settings.bind("daylight-mode", "daylightMode", () => this._weatherTick(false));
        this.settings.bind("latitude", "latitude", () => this._weatherTick(false));
        this.settings.bind("ambilight", "ambilight", live);
        this.settings.bind("wind", "wind", () => { mine("wind"); live(); });
        this.settings.bind("wind-gusts", "windGusts", live);
        this._wx.level = this._wx.target = this.weather === "off" ? 0 : 1;
        this._wxTimer = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
            this._weatherTick(false);
            return GLib.SOURCE_CONTINUE;
        });
        this.settings.bind("rain-speed", "rainSpeed", live);
        // the slider sets how fogged the pane is right now; rain and drying
        // carry on from there (fogNow = 1.5 * fog * wet)
        this.settings.bind("fog", "fog", () => { mine("fog"); if (this._wx) this._wx.wet = 1 / 1.5; live(); });
        this.settings.bind("fps", "fps", visual);
        this.settings.bind("pause-mode", "pauseMode", () => { if (this._effect) this._effect.onFullscreenChanged(); });
        this.settings.bind("lightning", "lightning", null);
        for (let [key, prop] of [
            ["sound-on", "soundOn"], ["sound-master", "soundMaster"], ["sound-mute-fullscreen", "soundMuteFullscreen"],
            ["sound-rain", "soundRain"], ["sound-rain-volume", "soundRainVolume"],
            ["sound-patter", "soundPatter"], ["sound-patter-volume", "soundPatterVolume"],
            ["sound-drips", "soundDrips"], ["sound-drips-volume", "soundDripsVolume"],
            ["sound-wind", "soundWind"], ["sound-wind-volume", "soundWindVolume"],
            ["sound-thunder", "soundThunder"], ["sound-thunder-volume", "soundThunderVolume"],            ])
            this.settings.bind(key, prop, sound);
        this.settings.bind("storm-chance", "stormChance", null);
        // the desklet's "Gewitter jetzt" button counts this up
        this.settings.bind("thunder-now", "thunderNow", () => this._startStorm());
        // the desklet's steer buttons write "<count> <clear|less|more|storm>"
        this.settings.bind("nudge", "nudge", () => this._nudge());
        this._thunderCount = 0;
        this._thunderStrength = 0.7;

        this._fsId = global.display.connect("in-fullscreen-changed", () => {
            if (this._effect)
                this._effect.onFullscreenChanged();
            this._sound.update();
        });
        this._monId = Main.layoutManager.connect("monitors-changed", visual);

        // roof over the focused window (physics rain, "over all windows")
        this._roofed = new Set();   // MetaWindow stable sequence numbers
        this.settings.bind("roof-key", "roofKey", () => this._bindRoofKey());
        this.settings.bind("roof-default", "roofDefault", () => this._roofed.clear());
        this._bindRoofKey();

        this._build();
        this._sound.update();
    }

    // how hard it rains right now: the amount setting times the weather
    // In changing weather, amount and wind wander slowly around the
    // settings; otherwise the settings apply as they are.
    // A storm (w.mix 0..1, fading in and out) takes over: far more rain than
    // 100 %, strong wind from the storm's side, gusts, a fogged pane.
    // the weather changes by itself: "random" (lots of change) or "natural" (long spells)
    get changing() {
        return this.weather === "random" || this.weather === "natural";
    }

    get rainNow() {
        if (this.rainStrength <= 0)
            return 0;   // amount 0 = no rain at all, not even a drifting drizzle
        let base = this._drift("rain", this.rainStrength) * this._wx.level;
        return base + (STORM_RAIN - base) * this._wx.mix;
    }
    // The pane fogs up while it keeps raining (see _weatherTick: wet), the
    // harder the rain the more; the setting is how far: at 50 % lasting heavy
    // rain or a storm fogs it to ~75 %, an hour of 5 % drizzle to ~10 %.
    get fogNow() {
        return Math.min(1, 1.5 * this.fog * (this._wx.wet || 0));
    }
    get windNow() {
        let base = this._drift("wind", this.wind);
        let gs = this._wx.gust;   // gust front of a passing shower
        if (gs > 0) base = Math.max(-1, Math.min(1, base + (base < -0.02 ? -1 : 1) * 0.5 * gs));
        let sw = this._wx.dir * Math.max(Math.abs(base), 0.8);
        return base + (sw - base) * this._wx.mix;
    }
    get gustsNow() {
        let g = Math.min(1, this.windGusts + 0.5 * this._wx.gust);
        return g + (Math.max(g, 0.85) - g) * this._wx.mix;
    }
    _drift(key, base) {
        let d = this._wd && this._wd[key];
        return this.changing && d ? d.v : base;
    }

    // One slowly wandering value: every 1-4 minutes it picks a new goal near
    // where it is (how far: weather-random), pulled a bit back towards the
    // setting, and glides there at most 15 % of its range per minute.
    _wander(key, base, lo, hi, now) {
        this._wd = this._wd || {};
        let d = this._wd[key];
        if (!d || !this.changing) {
            // fresh start (or a change by hand): stay put for a while first
            this._wd[key] = { v: base, target: base, next: now + 60 + Math.random() * 180 };
            return;
        }
        if (now >= d.next) {
            let spread = (hi - lo) * (0.08 + 0.3 * this.weatherRandom);
            let goal = d.v + (Math.random() * 2 - 1) * spread;
            if (this.weatherAnchor) {
                // anchored: stays in a band around the setting (wider with more randomness)
                let band = (hi - lo) * (0.1 + 0.25 * this.weatherRandom);
                goal = Math.max(base - band, Math.min(base + band, goal + 0.3 * (base - d.v)));
            }
            d.target = Math.max(lo, Math.min(hi, goal));
            d.next = now + 60 + Math.random() * 180;
        }
        let rate = (hi - lo) * 0.15 / 60 * 2;   // per 2 s tick
        d.v += Math.max(-rate, Math.min(rate, d.target - d.v));
    }

    // Weather, every 2 s. "random" alternates dry and rainy spells; their
    // lengths and the strength of each shower vary with weather-random.
    // Rain fades in and out over about 1.5 minutes.
    _weatherTick(changed) {
        let w = this._wx, now = GLib.get_monotonic_time() / 1e6;
        if (this.changing) {
            let rnd = this.weatherRandom;
            if (now >= w.until) {
                // the next spell is planned one ahead, so the forecast is real
                let first = !w.until;
                let ph = w.next && !first ? w.next
                    : this._planPhase(Math.random() < this.weatherWet / (this.weatherWet + this.weatherDry));
                w.raining = ph.raining;
                w.spell = ph.spell;
                w.cur = ph;
                w.curStart = now;
                w.until = now + ph.len;
                w.next = this._planPhase(!w.raining);
                if (ph.storm && !w.storm)
                    w.storm = { from: now, rainAt: now + (first ? 60 : 0), end: Math.min(w.until, now + (ph.stormLen || ph.len)), dir: this._stormDir() };
            }
            // the clouds of a coming storm show up a while before its rain
            if (!w.storm && !w.raining && w.next && w.next.storm && now >= w.until - STORM_LEAD_S)
                w.storm = { from: now, rainAt: w.until, end: w.until + (w.next.stormLen || w.next.len), dir: this._stormDir() };
            w.target = this._phaseTarget(w.cur, w.curStart, now, w.raining, w.spell);
            w.gust = this._cellGust(w.cur, w.curStart, now);
        } else {
            w.gust = 0;
            w.until = 0;
            w.target = this.weather === "off" ? 0 : 1;
        }
        if (w.storm && now >= w.storm.end)
            w.storm = null;
        if (w.storm)
            w.dir = w.storm.dir;
        let mt = w.storm && now >= w.storm.rainAt ? 1 : 0;
        w.mix += Math.max(-2 / 90, Math.min(2 / 60, mt - w.mix));
        if (w.storm && this.lightning && !this._boltId)
            this._armBolt();
        let step = (changed && !this.changing) || w.snap ? 1 : w.cur && w.cur.cells ? 2 / 40 : 2 / 90;
        w.snap = false;
        w.level += Math.max(-step, Math.min(step, w.target - w.level));
        this._wander("rain", this.rainStrength, 0, 1, now);
        // the pane's wetness: creeps toward what the current rain would give in
        // the long run (drizzle a little, a downpour fully); slowly, faster the
        // harder it rains (~25 min in drizzle, ~8 in a storm); dries in ~8 min
        // after the rain, ~3 in sunshine
        let r = this.rainNow, eq = Math.pow(Math.min(1, r / 0.8), 0.7);
        if (w.wet === undefined) w.wet = eq;
        let tau = eq > w.wet ? 900 / (0.5 + r) : w.sun > 0.2 ? 180 : 480;
        w.wet += (eq - w.wet) * (1 - Math.exp(-2 / tau));
        this._wander("wind", this.wind, -1, 1, now);
        this._sky(now);
        this._writeStatus(now);
        let sig = [this.rainNow, this.fogNow, this.windNow, this.gustsNow, ...w.light].map(v => v.toFixed(2)).join(" ") + (w.storm ? " S" : "");
        if (sig !== w.sent) {
            w.sent = sig;
            this._live();
            this._soundUpd();
        }
    }

    _planPhase(raining, noStorm) {
        let rnd = this.weatherRandom;
        let mean = (raining ? this.weatherWet : this.weatherDry) * 60;
        // natural: mostly near the setting, now and then hours or only minutes
        // (rain set to 40 min: ~10 % under 10 min, ~16 % over 2 h, a few over 4 h)
        let len = this.weather === "natural"
            ? Math.min(6 * 3600, Math.max(8 * 60, mean * Math.exp(1.1 * gauss())))
            : mean * (1 + rnd * 0.9 * (Math.random() * 2 - 1));
        let ph = { raining, len: Math.max(30, len), spell: 1 - rnd * 0.7 * Math.random(),
                   storm: raining && !noStorm && Math.random() < this.stormChance,
                   clear: 0.25 + 0.75 * Math.random() };   // dry spells: sunny or grey
        // a storm passes in 10-35 min; a longer rain phase goes on as rain after it
        if (ph.storm) ph.stormLen = Math.min(ph.len, (10 + 25 * Math.random()) * 60);
        if (raining && !ph.storm && Math.random() < 0.5) {
            // showers: cells pass by one after another, each its own length and
            // strength, with a gust front just before it; between them it only
            // drizzles or stays dry (sometimes with sun)
            ph.cells = [];
            ph.drizzle = Math.random() < 0.5 ? 0 : 0.06 + 0.1 * Math.random();
            let t = 15 + Math.random() * 60;
            while (t < ph.len - 120) {
                let dur = 150 + Math.random() * 390;
                ph.cells.push({ at: t, dur, peak: 0.55 + 0.75 * Math.random(), gust: 0.25 + 0.6 * Math.random() });
                t += dur * (0.6 + 0.5 * Math.random()) + 60 + Math.random() * 300 * (0.3 + rnd);
            }
            if (!ph.cells.length) delete ph.cells;
        }
        return ph;
    }

    // how much it rains in a phase at time t (0..~1.3, times the amount setting)
    _phaseTarget(ph, start, t, raining, spell) {
        if (!ph) return this._spellTarget(raining, spell, t);
        if (!ph.raining) return 0;
        if (!ph.cells) return this._spellTarget(true, ph.spell, t);
        let lv = ph.drizzle;
        for (let c of ph.cells) {
            let x = (t - start - c.at) / c.dur;
            if (x > 0 && x < 1) lv = Math.max(lv, c.peak * smooth(0, 0.22, x) * (1 - smooth(0.55, 1, x)));
        }
        return lv;
    }

    // the gust front of a shower cell, strongest shortly before its rain
    _cellGust(ph, start, t) {
        if (!ph || !ph.cells) return 0;
        let g = 0;
        for (let c of ph.cells) {
            let d = (t - start - c.at - c.dur * 0.1) / 40;
            g = Math.max(g, c.gust * Math.exp(-d * d));
        }
        return g;
    }

    // the cell of the current showers: seconds until the next one, or until this one is gone
    _cellInfo(now) {
        let w = this._wx, ph = w.cur;
        if (!this.changing || !ph || !ph.cells) return null;
        for (let c of ph.cells) {
            let a = w.curStart + c.at;
            if (now < a) return { next: a - now, left: -1 };
            if (now < a + c.dur) return { next: -1, left: a + c.dur - now };
        }
        return { next: -1, left: -1 };
    }

    // How high the sun is (degrees), from the clock, the date and the
    // latitude setting; the longitude is guessed from the time zone.
    _sunElev() {
        let d = GLib.DateTime.new_now_local();
        let off = d.get_utc_offset() / 3.6e9;
        let lon = (off - (d.is_daylight_savings() ? 1 : 0)) * 15;
        let lat = this.latitude * Math.PI / 180;
        let decl = 23.44 * Math.PI / 180 * Math.sin(2 * Math.PI * (284 + d.get_day_of_year()) / 365);
        let utc = d.get_hour() + d.get_minute() / 60 + d.get_seconds() / 3600 - off;
        let ha = (utc + lon / 15 - 12) * 15 * Math.PI / 180;
        return Math.asin(Math.sin(lat) * Math.sin(decl) + Math.cos(lat) * Math.cos(decl) * Math.cos(ha)) * 180 / Math.PI;
    }

    // Light outside: day/night, a warm low sun, sunshine when the rain is
    // over (it dries the pane), and sometimes a rainbow right after a shower.
    _sky(now) {
        let w = this._wx;
        let h = { day: 35, night: -15 }[this.daylightMode] ?? this._sunElev();
        w.elev = h;
        let day = smooth(-7, 6, h);
        let rain = this.rainNow;
        let warm = Math.max(0, 1 - Math.abs(h - 2) / 11) * (1 - 0.75 * Math.min(1, rain * 2 + w.mix));
        let clear = 0;
        if (this.weather === "off") clear = 0.85;
        else if (this.changing) clear = w.cur ? (w.cur.raining ? (w.cur.cells ? 0.6 * (w.cur.clear || 0.5) : 0) : (w.cur.clear || 0.6)) : 0.6;
        let sunT = rain < 0.03 && !w.storm ? clear * day : 0;
        w.sun += Math.max(-2 / 30, Math.min(2 / 90, sunT - w.sun));
        // a rainbow: the sun comes out while the shower moves on
        if (rain > 0.08) { w.lastWet = now; w.bowDone = false; }
        else if (rain < 0.03 && !w.bowDone && now - w.lastWet < 20 && w.lastWet) {
            w.bowDone = true;
            if (sunT > 0.4 && h > 3 && h < 42 && Math.random() < 0.35)
                w.bowUntil = now + 180 + Math.random() * 240;
        }
        let bowT = now < w.bowUntil ? Math.min(1, w.sun * 1.4) : 0;
        w.bow += Math.max(-2 / 60, Math.min(2 / 40, bowT - w.bow));
        w.light = [day, warm, w.sun, w.bow];
    }

    _stormDir() {
        let wd = this._drift("wind", this.wind);
        return Math.abs(wd) > 0.05 ? Math.sign(wd) : (Math.random() < 0.5 ? -1 : 1);
    }

    // "Gewitter jetzt": clouds now, the storm's rain a minute (lead) later
    _startStorm(lead = 60) {
        let w = this._wx, now = GLib.get_monotonic_time() / 1e6;
        let len = Math.max(8 * 60, Math.min(40 * 60, this.weatherWet * 60 * 0.6));
        w.storm = { from: now, rainAt: now + lead, end: now + lead + len, dir: this._stormDir() };
        if (this.changing) {
            w.raining = true;
            w.spell = 1;
            w.cur = { raining: true, spell: 1, storm: true };
            w.curStart = now;
            w.until = w.storm.end;
            w.next = this._planPhase(false);
        }
        this._weatherTick(false);
    }

    // The desklet's steer buttons: a nudge, not a setting. The weather turns
    // that way at its own pace, longer the bigger the change (a storm takes
    // ~9 min to pull away, light rain 2-3), and then carries on by itself:
    // the steered amount holds 20-40 min, then wanders again.
    _nudge() {
        let dir = String(this.nudge || "").split(" ")[1];
        if (!dir || !this.changing)
            return;
        let w = this._wx, now = GLib.get_monotonic_time() / 1e6, r = this.rainNow;
        this._wander("rain", this.rainStrength, 0, 1, now);   // the wandering amount exists
        let d = this._wd.rain;
        let steer = v => { d.target = Math.max(0, Math.min(1, v)); d.next = now + (20 + 20 * Math.random()) * 60; };
        let coming = w.storm && now < w.storm.rainAt;
        let calmNext = () => { if (w.next && w.next.storm) w.next = this._planPhase(w.next.raining, true); };
        if (dir === "less" && w.raining && !w.storm && r < 0.15)
            dir = "clear";
        if (dir === "clear" || dir === "less") {
            if (coming) {
                w.storm = null;   // its clouds pass by
                calmNext();
            } else if (w.storm) {
                // it pulls away; "less" leaves rain behind it
                w.storm.end = Math.min(w.storm.end, now + (dir === "clear" ? 240 + 300 * w.mix : 180 + 180 * w.mix));
                if (dir === "less") steer(Math.min(d.v, 0.55));
            }
            if (dir === "clear" && w.raining) {
                // the rain thins out, then stops
                let T = 120 + 300 * Math.min(1, r / 1.5) + (w.storm ? 120 : 0);
                w.until = Math.min(w.until, now + T);
                w.next = this._planPhase(false);
                steer(d.v * 0.4);
            } else if (dir === "less" && w.raining && !w.storm) {
                steer(d.v * 0.5);
            } else if (!w.raining) {
                // dry: stays dry for longer
                w.until += Math.max(10 * 60, 0.5 * Math.max(0, w.until - now));
                calmNext();
            }
        } else if (dir === "more") {
            if (!w.raining) {
                // clouds come in, rain in 2-4 min
                w.until = Math.min(w.until, now + 120 + 120 * Math.random());
                if (!w.next || !w.next.raining || w.next.storm) w.next = this._planPhase(true, true);
                steer(Math.max(d.v, 0.45));
            } else if (w.storm) {
                w.storm.end += 10 * 60;
                w.until = Math.max(w.until, w.storm.end);
            } else if (d.v >= 0.85) {
                this._startStorm(180);
            } else {
                // showers fill in to steady rain
                if (w.cur && w.cur.cells) {
                    w.cur = { raining: true, spell: 1, clear: w.cur.clear };
                    w.curStart = now;
                }
                steer(d.v * 1.5 + 0.15);
                w.until = Math.max(w.until, now + 20 * 60);
            }
        } else if (dir === "storm") {
            if (w.storm) {
                w.storm.end += 10 * 60;
                if (w.raining) w.until = Math.max(w.until, w.storm.end);
            } else if (w.raining) {
                this._startStorm(120);
            } else {
                // clouds build up for 4 min, then the storm's rain
                let len = Math.max(8 * 60, Math.min(40 * 60, this.weatherWet * 60 * 0.6));
                w.storm = { from: now, rainAt: now + 240, end: now + 240 + len, dir: this._stormDir() };
                w.until = now + 240;
                w.next = { raining: true, len, spell: 1, storm: true, clear: 0.5 };
            }
        }
        this._weatherTick(false);
    }

    // Lightning at random moments while a storm is overhead; the thunder
    // follows after the time sound needs from where it struck.
    // While the clouds are still coming it rumbles far away: rare, quiet,
    // late; it grows closer until the storm is overhead.
    _near() {
        let w = this._wx, s = w.storm;
        if (!s) return 0;
        let now = GLib.get_monotonic_time() / 1e6;
        let a = Math.max(0, Math.min(1, (now - s.from) / Math.max(1, s.rainAt - s.from)));
        return Math.max(a * a, w.mix);
    }

    _armBolt() {
        let near = this._near();
        let mean = near < 1 ? 26 - 17 * near : 9 - 5 * this._wx.mix;
        let ms = Math.round(1000 * Math.min(40, -Math.log(1 - Math.random()) * mean + 1.5));
        this._boltId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
            this._boltId = 0;
            if (!this._wx.storm || !this.lightning || !this.settings)
                return GLib.SOURCE_REMOVE;
            // Where it strikes decides everything: an overhead storm strikes
            // 0.3-6 km away (mostly close), an approaching one further off.
            // Close strikes come down in view (a visible channel and a real
            // flash); far ones only light the clouds a little. Loudness falls
            // with distance.
            let near = this._near();
            let km = 0.3 + 6 * (1 - near) + Math.pow(Math.random(), 1.6) * (5.5 + 4 * (1 - near));
            let visible = km < 3 && Math.random() < 0.85;
            let strength = Math.max(0.1, Math.min(1, 1 - km / 9));
            if (this._effect && this._effect.bolt)
                this._effect.bolt(strength, visible);
            else
                this.flash(visible ? strength : 0.1);
            // the sound player times the thunder itself (km / 343 m/s after
            // this moment, its own buffering taken off)
            this._thunderCount++;
            this._thunderStrength = strength;
            this._thunderKm = km;
            this._thunderAt = GLib.get_real_time() / 1e6;
            if (this._soundUpd) this._soundUpd();
            this._armBolt();
            return GLib.SOURCE_REMOVE;
        });
    }

    // showers come and go a little even while it rains
    _spellTarget(raining, spell, t) {
        return raining ? spell * (1 - 0.3 * this.weatherRandom * (0.5 + 0.5 * Math.sin(t / 37))) : 0;
    }

    // What the weather will be in dt seconds, from what is already decided:
    // the current and the planned next spell, the 1.5 min fades, and where
    // the wandering amount and wind are heading.
    _predict(dt, now) {
        let w = this._wx, level = w.level, t = now, end = now + dt;
        while (t < end) {
            let step = Math.min(10, end - t);
            t += step;
            let target;
            if (!this.changing)
                target = this.weather === "off" ? 0 : 1;
            else if (t < w.until || !w.next)
                target = this._phaseTarget(w.cur, w.curStart, t, w.raining, w.spell);
            else if (t < w.until + w.next.len)
                target = this._phaseTarget(w.next, w.until, t);
            else
                target = this._spellTarget(!w.next.raining, 0.8, t);   // beyond what is planned: a guess
            let sp = (t < w.until ? w.cur : w.next) && (t < w.until ? w.cur : w.next).cells ? 40 : 90;
            level += Math.max(-step / sp, Math.min(step / sp, target - level));
        }
        let storm = (w.storm && end >= w.storm.rainAt && end < w.storm.end) ||
            (this.changing && w.next && w.next.storm && end >= w.until && end < w.until + (w.next.stormLen || w.next.len));
        let glide = (key, base, range) => {
            let d = this._wd && this._wd[key];
            if (!this.changing || !d) return base;
            let r = range * 0.15 / 60 * dt;
            return d.v + Math.max(-r, Math.min(r, d.target - d.v));
        };
        let rain = glide("rain", this.rainStrength, 0.95) * level, wind = glide("wind", this.wind, 2);
        if (storm) {
            rain = STORM_RAIN;
            wind = w.dir * Math.max(Math.abs(wind), 0.8);
        }
        return { rain, wind, storm: !!storm };
    }

    // Live weather for the desklet, in the runtime dir (RAM), every 2 s.
    _writeStatus(now) {
        let w = this._wx;
        let st = {
            active: !!this.active, mode: this.weather,
            rain: this.rainNow, fog: this.fogNow, wind: this.windNow, gusts: this.gustsNow,
            storm: w.mix, stormComing: !!(w.storm && now < w.storm.rainAt),
            stormIn: w.storm ? Math.max(0, w.storm.rainAt - now) : -1,
            raining: this.changing ? w.raining : this.weather !== "off",
            phaseLeft: this.changing ? Math.max(0, w.until - now) : -1,
            showers: !!(this.changing && w.cur && w.cur.cells && w.raining), cell: this._cellInfo(now),
            day: w.light[0], sun: w.sun, bow: w.bow, elev: w.elev,
            forecast: [5, 10, 15, 20, 30].map(m => Object.assign({ min: m }, this._predict(m * 60, now))),
        };
        try {
            GLib.file_set_contents(STATUS_PATH, JSON.stringify(st));
        } catch (e) {}
    }

    _bindRoofKey() {
        Main.keybindingManager.removeHotKey("cinnamon-rain-roof");
        if (this.roofKey)
            Main.keybindingManager.addHotKey("cinnamon-rain-roof", this.roofKey, () => {
                let w = global.display.focus_window;
                if (!w)
                    return;
                let id = w.get_stable_sequence();
                if (this._roofed.has(id))
                    this._roofed.delete(id);
                else
                    this._roofed.add(id);
            });
    }

    disable() {
        if (this._rebuildId)
            GLib.source_remove(this._rebuildId);
        this._rebuildId = 0;
        global.display.disconnect(this._fsId);
        Main.layoutManager.disconnect(this._monId);
        Main.keybindingManager.removeHotKey("cinnamon-rain-roof");
        try { Gio.File.new_for_path(STATUS_PATH).delete(null); } catch (e) {}   // desklet: "off"
        if (this._boltId)
            GLib.source_remove(this._boltId);
        this._boltId = 0;
        if (this._wxTimer)
            GLib.source_remove(this._wxTimer);
        this._wxTimer = 0;
        this._sound.stop();
        this._destroyEffect();
        this.settings.finalize();
        this.settings = null;
    }

    _build() {
        this._destroyEffect();
        if (!this.active)
            return;
        this._effect = this.effect === "rain" ? new GlassRain(this) : new PhysicsRain(this);
        try {
            this._effect.build();
        } catch (e) {
            global.logError(e);
            this._destroyEffect();
        }
    }

    _destroyEffect() {
        if (!this._effect)
            return;
        try {
            this._effect.destroy();
        } catch (e) {
            global.logError(e);
        }
        this._effect = null;
    }

    // debounced: dragging a slider fires dozens of changes
    _rebuild() {
        if (this._rebuildId || !this.settings)
            return;
        this._rebuildId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 200, () => {
            this._rebuildId = 0;
            if (this.settings)
                this._build();
            return GLib.SOURCE_REMOVE;
        });
    }

    flash(strength) {
        if (this.lightning && this._effect && this._effect.flash)
            this._effect.flash(strength);
    }
}

// ---------------------------------------------------------------------------
// Rain with real drop physics: the separate rainglass program (C/OpenGL) draws
// a desktop-level window under the icons. We drive it over its stdin; when
// stdin closes it quits, so it can never outlive the extension.
class PhysicsRain {
    constructor(ctl) {
        this._ctl = ctl;
        this._proc = null;
        this._in = null;
    }

    build() {
        let bin = GLib.build_filenamev([extPath, "rainglass", "rainglass"]);
        if (!GLib.file_test(bin, GLib.FileTest.IS_EXECUTABLE))
            throw new Error("rainglass is not built: run rainglass/build.sh");
        this._above = this._ctl.layer === "above";
        this._proc = Gio.Subprocess.new(this._above ? [bin, "--above"] : [bin], Gio.SubprocessFlags.STDIN_PIPE);
        this._in = this._proc.get_stdin_pipe();
        this.updateParams();
        this.onFullscreenChanged();
        // keep the rain under nemo's icon windows: the renderer's own lower
        // request is ignored by the WM while another app has focus, so a
        // restart left it over the icons until a click on the desktop
        this._restackId = global.display.connect("restacked", () => {
            if (!this._lowLater)
                this._lowLater = GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
                    this._lowLater = 0;
                    this._keepLow();
                    return GLib.SOURCE_REMOVE;
                });
        });
        // where windows (and, over all windows, roofs) are, a few times a
        // second: the overlay needs them, Ambilight in both layers
        this._winTimer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 150, () => {
            this._sendWindows();
            return GLib.SOURCE_CONTINUE;
        });
    }

    _keepLow() {
        let desk = global.get_window_actors().map(a => a.meta_window)
            .filter(w => w && w.get_window_type() === Meta.WindowType.DESKTOP);
        desk = global.display.sort_windows_by_stacking(desk);
        let rain = desk.find(w => /rainglass/i.test(w.get_wm_class() || ""));
        if (rain && desk[0] !== rain)
            rain.lower();
    }

    _sendWindows() {
        if (!this._above && !this._ctl.ambilight)
            return;
        let ws = global.workspace_manager.get_active_workspace();
        let wins = [], xids = [], roofs = [], alive = new Set(), cand = [];
        for (let a of global.get_window_actors()) {
            let w = a.meta_window;
            if (!w || w.minimized || !w.located_on_workspace(ws))
                continue;
            if (w.get_window_type() === Meta.WindowType.DESKTOP || /rainglass/i.test(w.get_wm_class() || ""))
                continue;
            let r = w.get_frame_rect();
            let id = w.get_stable_sequence();
            alive.add(id);
            wins.push(r);
            // the window's own X id and client size: Ambilight reads the
            // picture from the window itself, not the screen (where our own
            // drops run over it)
            let xid = 0, c = r;
            try { xid = w.get_xwindow() || 0; c = w.frame_rect_to_client_rect(r); } catch (e) {}
            xids.push(xid + " " + c.width + " " + c.height);
            // roof: on by default for normal windows (the hotkey switches it
            // off and on per window), always in fullscreen
            let def = this._ctl.roofDefault && w.get_window_type() === Meta.WindowType.NORMAL;
            cand.push({ id, r, on: w.is_fullscreen() || (def !== this._ctl._roofed.has(id)), mine: this._ctl._roofed.has(id) });
        }
        // Windows go out bottom to top (the 16 topmost); each roof says which
        // of them is its window, so the renderer hides roof and water where a
        // window in front of it covers them.
        let base = Math.max(0, cand.length - 16);
        cand.forEach((c, i) => {
            if (c.on && this._above)
                roofs.push(c.id + " " + c.r.x + " " + c.r.y + " " + c.r.width + " " + c.r.height + " " + (i - base));
        });
        // forget roofs of windows that were closed
        for (let id of this._ctl._roofed)
            if (!alive.has(id) && !global.get_window_actors().some(a => a.meta_window && a.meta_window.get_stable_sequence() === id))
                this._ctl._roofed.delete(id);
        let w16 = wins.slice(-16);
        let msg = "WINS " + w16.length + w16.map(r => " " + r.x + " " + r.y + " " + r.width + " " + r.height).join("") + "\n" +
                  "XIDS " + w16.length + xids.slice(-16).map(s => " " + s).join("") + "\n" +
                  "ROOFS " + roofs.slice(-16).length + roofs.slice(-16).map(s => " " + s).join("");
        if (msg !== this._lastMsg) {
            this._lastMsg = msg;
            this._send(msg);
        }
    }

    destroy() {
        if (this._restackId)
            global.display.disconnect(this._restackId);
        if (this._lowLater)
            GLib.source_remove(this._lowLater);
        this._restackId = this._lowLater = 0;
        if (this._winTimer)
            GLib.source_remove(this._winTimer);
        this._winTimer = 0;
        if (this._in) {
            try { this._in.close(null); } catch (e) {}
        }
        this._in = null;
        let proc = this._proc;
        this._proc = null;
        // closing stdin makes it quit; make sure after a moment
        if (proc)
            GLib.timeout_add(GLib.PRIORITY_DEFAULT, 1500, () => {
                try { proc.force_exit(); } catch (e) {}
                return GLib.SOURCE_REMOVE;
            });
    }

    _send(line) {
        if (!this._in)
            return;
        try {
            this._in.write_all(new TextEncoder().encode(line + "\n"), null);
        } catch (e) {
            global.logError("rainglass: " + e);
            this._in = null;
        }
    }

    updateParams() {
        let c = this._ctl;
        this._send("CFG " + [c.rainNow.toFixed(3), c.rainSpeed, c.fogNow.toFixed(3), c.fps, global.ui_scale || 1, c.windNow.toFixed(3), c.gustsNow.toFixed(3)].join(" "));
        this._send("STORM " + (c._wx.storm ? 1 : 0) + " " + c._wx.dir);
        this._send("LIGHT " + c._wx.light.map(v => v.toFixed(3)).join(" "));
        this._send("AMBI " + (c.ambilight ? 1 : 0));
    }

    onFullscreenChanged() {
        this._send("PAUSE " + (fullscreenBlocks(this._ctl.pauseMode) ? 1 : 0));
    }

    flash(strength) {
        this._send("FLASH " + strength.toFixed(2));
    }

    bolt(strength, visible) {
        this._send("BOLT " + strength.toFixed(2) + " " + (visible ? 1 : 0));
    }
}

// ---------------------------------------------------------------------------
// Rain on glass: a fragment shader on the wallpaper actor. The wallpaper is
// only visible where no window covers it, so windows stay clean by design.
class GlassRain {
    constructor(ctl) {
        this._ctl = ctl;
        this._fx = null;
        this._timer = 0;
        this._flashTimer = 0;
        this._flash = 0;
    }

    build() {
        let [ok, src] = GLib.file_get_contents(GLib.build_filenamev([extPath, "glass.frag"]));
        if (!ok)
            throw new Error("glass.frag not readable");
        this._fx = new Clutter.ShaderEffect({ shader_type: Clutter.ShaderType.FRAGMENT_SHADER });
        this._fx.set_shader_source(new TextDecoder().decode(src));
        this._actor = global.background_actor;
        this._actor.add_effect_with_name("cinnamon-rain-glass", this._fx);
        this._t0 = GLib.get_monotonic_time();
        this._tOffset = Math.random() * 1000;
        this.updateParams();
        this.onFullscreenChanged();
    }

    destroy() {
        this._stopTimer();
        if (this._flashTimer)
            GLib.source_remove(this._flashTimer);
        this._flashTimer = 0;
        if (this._fx && this._actor)
            this._actor.remove_effect(this._fx);
        this._fx = null;
    }

    // GJS can't pass vec2/arrays to set_uniform_value, so only floats
    _set(name, x) {
        let v = new GObject.Value();
        v.init(GObject.TYPE_FLOAT);
        v.set_float(x);
        this._fx.set_uniform_value(name, v);
    }

    updateParams() {
        if (!this._fx)
            return;
        let c = this._ctl;
        this._set("resx", this._actor.width);
        this._set("resy", this._actor.height);
        this._set("px", global.ui_scale || 1);
        this._set("rain", c.rainNow);
        this._set("speed", c.rainSpeed);
        this._set("fog", c.fog);
        this._set("flash", this._flash);
        this._rectKey = null;
        this._tick();
    }

    _tick() {
        // wrap time so float precision in the shader stays fine
        let t = ((GLib.get_monotonic_time() - this._t0) / 1e6 + this._tOffset) % 10000;
        this._set("t", t);
        // window rects a few times per second: the shader skips covered pixels
        this._frame = (this._frame || 0) + 1;
        if (this._frame % 8 === 1)
            this._updateRects();
    }

    _updateRects() {
        let ws = global.workspace_manager.get_active_workspace();
        let rects = [];
        for (let a of global.get_window_actors()) {
            let w = a.meta_window;
            if (!w || w.minimized || w.get_window_type() === Meta.WindowType.DESKTOP || !w.located_on_workspace(ws))
                continue;
            let r = w.get_frame_rect();
            if (r.width > 0 && r.height > 0)
                rects.push(r);
        }
        rects.sort((a, b) => b.width * b.height - a.width * a.height);
        rects = rects.slice(0, 12);
        let key = rects.map(r => r.x + "," + r.y + "," + r.width + "," + r.height).join(";");
        if (key === this._rectKey)
            return;
        this._rectKey = key;
        this._set("wn", rects.length);
        rects.forEach((r, i) => {
            this._set("w" + (4 * i), r.x);
            this._set("w" + (4 * i + 1), r.y);
            this._set("w" + (4 * i + 2), r.width);
            this._set("w" + (4 * i + 3), r.height);
        });
    }

    onFullscreenChanged() {
        // a fullscreen game anywhere: stop animating (no redraws, no cost)
        if (fullscreenBlocks(this._ctl.pauseMode))
            this._stopTimer();
        else if (!this._timer)
            this._timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, Math.round(1000 / Math.max(10, this._ctl.fps)), () => {
                if (!this._fx)
                    return GLib.SOURCE_REMOVE;
                this._tick();
                return GLib.SOURCE_CONTINUE;
            });
    }

    _stopTimer() {
        if (this._timer)
            GLib.source_remove(this._timer);
        this._timer = 0;
    }

    // lightning: brighten the scene in a double flicker
    flash(strength) {
        if (!this._fx || this._flashTimer)
            return;
        let peak = 0.15 + 0.35 * strength;
        let steps = [peak, peak * 0.4, 0, 0, peak * 0.6, peak * 0.25, 0.1 * peak, 0];
        let i = 0;
        this._flashTimer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 45, () => {
            if (!this._fx) {
                this._flashTimer = 0;
                return GLib.SOURCE_REMOVE;
            }
            this._flash = steps[i++];
            this._set("flash", this._flash);
            if (i < steps.length)
                return GLib.SOURCE_CONTINUE;
            this._flashTimer = 0;
            return GLib.SOURCE_REMOVE;
        });
    }
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Runs rainsound.py, feeds it a JSON config it polls, and turns its
// "FLASH x" lines into lightning.
class SoundEngine {
    constructor(ctl) {
        this._ctl = ctl;
        this._proc = null;
        this._cancel = null;
        this._lastStart = -SOUND_RETRY_S;
        let dir = GLib.build_filenamev([GLib.get_user_cache_dir(), "cinnamon-rain"]);
        GLib.mkdir_with_parents(dir, 0o755);
        this._cfgPath = GLib.build_filenamev([dir, "sound.json"]);
    }

    update() {
        let c = this._ctl;
        if (!c.settings)
            return;
        let layer = (on, vol) => ({ on: !!on, volume: vol });
        let cfg = {
            paused: !!c.soundMuteFullscreen && fullscreenBlocks("games"),
            master: c.soundMaster,
            intensity: c.rainNow,
            rain: layer(c.soundRain, c.soundRainVolume),
            patter: layer(c.soundPatter, c.soundPatterVolume),
            drips: layer(c.soundDrips, c.soundDripsVolume),
            wind: layer(c.soundWind, c.soundWindVolume),
            thunder: { on: !!c.soundThunder, volume: c.soundThunderVolume, frequency: 0 },
            thunder_now: c._thunderCount || 0,
            thunder_strength: c._thunderStrength || 0.7,
            thunder_km: c._thunderKm || 2,
            thunder_at: c._thunderAt || 0,
            // the wind sound follows the weather: its gusts, the shower's gust front, storms
            wind_now: c.windNow, gusts: c.gustsNow, gust_front: c._wx.gust || 0, storm: c._wx.mix || 0,
        };
        try {
            GLib.file_set_contents(this._cfgPath, JSON.stringify(cfg));  // atomic
        } catch (e) {
            global.logError(e);
        }
        // no sound (and no thunder) while the weather is dry, unless the wind blows
        let audible = c.rainNow > 0.02 || (c.soundWind && Math.abs(c.windNow) > 0.03);
        if (c.active && (c.effect === "rain" || c.effect === "physics") && c.soundOn && audible)
            this._start();
        else
            this.stop();
    }

    _start() {
        let now = GLib.get_monotonic_time() / 1e6;
        if (this._proc || now - this._lastStart < SOUND_RETRY_S)
            return;
        this._lastStart = now;
        try {
            this._proc = Gio.Subprocess.new(
                ["python3", "-u", GLib.build_filenamev([extPath, "rainsound.py"]), this._cfgPath],
                Gio.SubprocessFlags.STDOUT_PIPE);
        } catch (e) {
            global.logError(e);
            return;
        }
        this._cancel = new Gio.Cancellable();
        this._read(new Gio.DataInputStream({ base_stream: this._proc.get_stdout_pipe() }), this._proc, this._cancel);
    }

    _read(stream, proc, cancel) {
        stream.read_line_async(GLib.PRIORITY_DEFAULT, cancel, (s, res) => {
            let line = null;
            try {
                [line] = stream.read_line_finish_utf8(res);
            } catch (e) {
                return;  // cancelled
            }
            if (this._proc !== proc)
                return;
            if (line === null) {  // process ended on its own
                this._proc = null;
                return;
            }
            let m = line.match(/^FLASH\s+([0-9.]+)/);
            if (m)
                this._ctl.flash(parseFloat(m[1]));
            this._read(stream, proc, cancel);
        });
    }

    stop() {
        if (this._cancel)
            this._cancel.cancel();
        this._cancel = null;
        if (this._proc)
            this._proc.force_exit();
        this._proc = null;
    }
}
