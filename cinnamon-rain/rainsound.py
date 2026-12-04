#!/usr/bin/env python3
"""Rain ambience player for the cinnamon-rain extension.

Rain and patter are computed live from noise when there is no recording for
them (RainSynth); recordings in the sounds/ folder next to this script win:
  rain*    steady rain        (loop)
  window*  rain on the window (loop)       -> "patter" in the config
  drip*    drips              (loop)
  wind*    wind               (loop)
  thunder* thunder claps      (one-shots, when the extension's storm calls for one;
                               synthesized when there are none)
Any format ffmpeg can read. A layer without files stays silent.

Usage:  rainsound.py CONFIG_JSON              live, streams to pw-play
        rainsound.py CONFIG_JSON --render OUT.wav SECONDS
The config is re-read while running. Before a thunder clap it prints
"FLASH <strength>" so the extension can flash the screen.
"""
import glob
import json
import os
import random
import signal
import subprocess
import threading
import time
import sys
import wave

import numpy as np

SR = 48000
BLOCK = 2048
XFADE = 2 * SR          # loop crossfade
SOUNDS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sounds")
EXTS = (".ogg", ".wav", ".mp3", ".flac", ".opus", ".m4a")
LOOPS = {"rain": "rain", "patter": "window", "drips": "drip", "wind": "wind"}

DEFAULTS = {
    "paused": False, "master": 0.6, "intensity": 0.5,
    "rain": {"on": True, "volume": 0.8}, "patter": {"on": True, "volume": 0.6},
    "drips": {"on": True, "volume": 0.4}, "wind": {"on": False, "volume": 0.4},
    "thunder": {"on": True, "volume": 0.8, "frequency": 0.3},
    "thunder_now": 0,
    "wind_now": 0.0, "gusts": 0.0, "gust_front": 0.0, "storm": 0.0,
}


def log(*a):
    print(*a, file=sys.stderr, flush=True)


def files(prefix):
    return sorted(f for f in glob.glob(os.path.join(SOUNDS, prefix + "*")) if f.lower().endswith(EXTS))


def decode(path):
    """Any audio file -> float32 stereo at SR via ffmpeg."""
    try:
        raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "f32le", "-ac", "2", "-ar", str(SR), "-"],
                             capture_output=True, check=True, timeout=120).stdout
    except Exception as e:
        log("cannot decode", path, e)
        return None
    a = np.frombuffer(raw, dtype=np.float32).reshape(-1, 2)
    return a if len(a) > SR // 4 else None


def make_loop(a):
    """Crossfade the tail into the head so the loop has no seam."""
    if len(a) < 3 * XFADE:
        return a
    ramp = np.linspace(0.0, 1.0, XFADE, dtype=np.float32)[:, None]
    loop = a[:-XFADE].copy()
    loop[:XFADE] = loop[:XFADE] * ramp + a[-XFADE:] * (1.0 - ramp)
    return loop


def load_config(path, old):
    try:
        with open(path) as f:
            new = json.load(f)
    except Exception:
        return old
    cfg = json.loads(json.dumps(DEFAULTS))
    for k, v in new.items():
        if isinstance(v, dict) and isinstance(cfg.get(k), dict):
            cfg[k].update(v)
        else:
            cfg[k] = v
    return cfg


def shape(x, lo=None, hi=None, order=2, tilt=0.0):
    """FFT filter (circular, so a filtered loop stays seamless): high-pass lo,
    low-pass hi, tilt in dB per octave."""
    n = x.shape[0]
    f = np.fft.rfftfreq(n, 1 / SR)
    f[0] = 1e-3
    g = np.ones_like(f)
    if lo:
        g *= 1 / np.sqrt(1 + (lo / f) ** (2 * order))
    if hi:
        g *= 1 / np.sqrt(1 + (f / hi) ** (2 * order))
    if tilt:
        g *= (f / 1000.0) ** (tilt / 6.02)
        g[f < 20] = 0
    if x.ndim == 2:
        g = g[:, None]
    return np.fft.irfft(np.fft.rfft(x, axis=0) * g, n=n, axis=0)


def rain_amt(i):
    """The extension's rain (1 = 100 %, a storm 1.5) -> the synth's amount.
    Up to 50 % and at 100 % as before (0.75 * i); in between it climbs faster,
    so 70 % already has some of the heavy rain's rush (user: 70 % sounded
    like 50 %); a storm reaches the full downpour."""
    if i <= 0.5:
        return 0.75 * i
    if i <= 1.0:
        x = (i - 0.5) / 0.5
        return 0.375 + 0.375 * (1 - (1 - x) ** 2)
    return min(1.0, 0.75 + 0.5 * (i - 1.0))


class RainSynth:
    """Rain on the window, computed live from the rain amount (0..1). Recipe the
    user approved by ear (2026-12-03):
      drops   short noise bursts, no tone; rate 1 -> ~190/s and size grow with
              the amount, a small drop is high, a big one low; loudness comes
              only from how many and how big
      > 0.5   the patter's tempo is capped (flat from 0.75, past ~200 clicks/s
              it sounds like a Geiger counter); more rain goes into a duller
              wash, a water film dampens the hits, a low roar and runoff join
    patter() = drops on glass and sill, wash() = everything that rushes."""
    LOOP = 20 * SR
    GAIN = 3.0          # default sliders (0.5 x 0.6) ~ the level of the approved samples

    def __init__(self):
        self.rng = rng = np.random.default_rng()
        self.pane = self._kernels(7000, 1200)
        self.sill = self._kernels(1200, 250)
        self.acc = np.zeros((BLOCK + max(len(k) for k in self.sill[1]) + 16, 2))
        n = self.LOOP

        def noise(lo, hi, tilt):
            return shape(rng.standard_normal((n, 2)), lo, hi, tilt=tilt)

        def env(lo, hi):
            e = shape(rng.standard_normal(n), lo, hi)
            return e / (e.std() + 1e-9)
        # same raw (unnormalized) levels as the approved prototype
        wash = noise(250, 3000, -3) * np.clip(1 + 0.15 * env(15, 80), 0.3, 2)[:, None]
        # steady: its swelling comes from the wind's gusts (a slow wobble of its
        # own came in audible, regular waves)
        roar = noise(50, 800, -4)
        wob = env(3, 14) ** 2
        run = noise(250, 1100, 0) * (wob / wob.mean())[:, None]
        self.washL = shape(0.2 * wash, 50, 6500).astype(np.float32)
        self.roarL = shape(0.25 * roar, 50, 6500).astype(np.float32)
        self.runL = shape(0.06 * run, 50, 6500).astype(np.float32)
        self.pos = 0
        self.amt = None

    def _kernels(self, f_hi, f_lo, nb=12):
        """Per pitch bucket a burst and its water-film (1.8 kHz lowpass) twin."""
        centers = f_lo * (f_hi / f_lo) ** (np.arange(nb) / (nb - 1))
        ks, lps = [], []
        for f in centers:
            dec = 3.0 / f                                   # ~3 cycles: a click with colour
            L = int(dec * 6 * SR) + 8
            k = np.zeros(2 * L)
            k[:L] = self.rng.standard_normal(L) * np.exp(-np.arange(L) / SR / dec)
            k = shape(shape(k, f / 2, f * 2), 50, 6500)
            k /= np.sqrt((k ** 2).sum()) + 1e-9
            ks.append(k)
            lps.append(shape(k, None, 1800))
        return centers, ks, lps

    def _hits(self, bank, rate, size0, gain, a, film, pitch=1.0):
        centers, ks, lps = bank
        rng = self.rng
        for _ in range(rng.poisson(rate * BLOCK / SR)):
            size = min(3.0, max(0.05, rng.lognormal(np.log(size0 + (1 - size0) * a), 0.45)))
            fc = centers[-1] / (1 + 2.5 * size) * pitch    # small drop = high, big = low
            b = int(np.abs(np.log(centers) - np.log(fc)).argmin())
            k = ks[b] * (1 - film) + lps[b] * film
            pan = rng.uniform(0.1, 0.9)
            i = rng.integers(0, BLOCK)
            amp = gain * size
            self.acc[i:i + len(k), 0] += k * amp * np.sqrt(1 - pan)
            self.acc[i:i + len(k), 1] += k * amp * np.sqrt(pan)

    def block(self, amt, gust=0.0):
        """-> (patter, wash) for the next BLOCK samples; gust 0..1 swells the roar."""
        amt = min(1.0, max(0.0, amt))
        self.amt = amt if self.amt is None else self.amt + (amt - self.amt) * (1 - np.exp(-BLOCK / SR / 2.0))
        a = self.amt
        u = min(1.0, max(0.0, (a - 0.5) / 0.25))
        ha = min(a, 0.5) + 0.1 * u * u * (3 - 2 * u)       # tempo cap
        pour = min(1.0, max(0.0, (a - 0.5) / 0.5))
        up = min(1.0, max(0.0, (a - 0.4) / 0.6)) ** 2
        # the bright ticks turn scratchy once they come fast: from light-medium
        # rain on they fade into the duller (water film) version
        v = min(1.0, max(0.0, (a - 0.3) / 0.45))
        film = 0.9 * v * v * (3 - 2 * v)
        # fast heavy rain crackled sharply: above 0.5 (the approved light part
        # stays as it is) the pane's ticks get a little lower, i.e. softer
        hv = min(1.0, max(0.0, (a - 0.5) / 0.3))
        pitch = 1.0 - 0.3 * hv * hv * (3 - 2 * hv)
        # indoors you only hear the drops that hit your own pane: few in light rain
        # (~2/s drizzle, ~10/s light), and those are the bigger, lower ones
        # dry (0 %, e.g. only wind playing): no drops at all; the rates above
        # never reach 0 on their own (6300**0 = 1 drop/s)
        dry = min(1.0, a / 0.015)
        self._hits(self.pane, dry * 6300 ** ha, 0.45, 0.3 * (1 - 0.3 * (1 - pitch)), ha, film, pitch)   # same loudness
        self._hits(self.sill, dry * 0.2 * (40 / 0.2) ** ha, 0.4, 0.3, ha, film)
        patter = self.acc[:BLOCK].astype(np.float32)
        self.acc = np.roll(self.acc, -BLOCK, axis=0)
        self.acc[-BLOCK:] = 0
        idx = (self.pos + np.arange(BLOCK)) % self.LOOP
        self.pos = (self.pos + BLOCK) % self.LOOP
        wash = self.washL[idx] * (pour * pour) + (self.roarL[idx] * (0.9 + 0.4 * gust) + self.runL[idx]) * up
        return patter * self.GAIN, wash * self.GAIN


class Wind:
    """Wind outside the window. Mostly a quiet, slowly breathing whoosh you
    hardly notice; now and then a gust swells and fades over a few seconds.
    Gusts come at random times, more often the rougher the weather (rain,
    wind setting, storm), and a passing shower's gust front swells it too."""
    LOOP = 30 * SR

    def __init__(self, rng):
        self.rng = rng
        n = self.LOOP

        def band(lo, hi, tilt):
            x = shape(rng.standard_normal((n, 2)), lo, hi, tilt=tilt)
            return (x / (x.std() + 1e-9)).astype(np.float32)
        self.low = band(60, 450, -3)      # the body of it
        self.high = band(250, 1400, -2)   # strong gusts get brighter
        self.pos = 0
        self.t = 0.0
        self.breath = 0.5                 # slow random drift of the base
        self.gusts = []                   # [start, peak, attack, hold, decay]
        self.next = None
        self.front = 0.0
        self.level = None

    def _gust(self, g):
        t0, peak, a, h, d = g
        x = self.t - t0
        if x < 0:
            return 0.0
        if x < a:
            return peak * 0.5 * (1 - np.cos(np.pi * x / a))
        if x < a + h:
            return peak
        if x < a + h + d:
            return peak * 0.5 * (1 + np.cos(np.pi * (x - a - h) / d))
        return 0.0

    def block(self, c):
        """-> (signal, gust 0..1) for the next BLOCK samples."""
        rng, dt = self.rng, BLOCK / SR
        wind = min(1.0, abs(float(c.get("wind_now", 0.0))))
        storm = min(1.0, max(0.0, float(c.get("storm", 0.0))))
        rough = min(1.0, 0.35 * min(1.0, float(c.get("intensity", 0.0))) + 0.45 * wind
                    + 0.3 * float(c.get("gusts", 0.0)) + 0.5 * storm)
        # calm: a gust every ~3 min; rough weather / storm: every ~15 s
        mean = 180.0 / (1.0 + 11.0 * rough * rough)
        if self.next is None:
            self.next = self.t + rng.exponential(mean)
        self.next = min(self.next, self.t + 3.0 * mean)   # weather got rougher
        if self.t >= self.next:
            # gusts need wind: none while calm, full from ~30 km/h (user: heard one at 0 km/h)
            peak = (0.25 + 0.6 * rough) * rng.uniform(0.6, 1.0) * min(1.0, wind / 0.4 + storm)
            self.gusts.append([self.t, peak, rng.uniform(1.5, 3.5), rng.uniform(0.3, 2.0), rng.uniform(3.0, 7.0)])
            self.next = self.t + rng.exponential(mean)
        gust = sum(self._gust(g) for g in self.gusts)
        self.gusts = [g for g in self.gusts if self.t - g[0] < g[2] + g[3] + g[4]]
        # the shower's gust front (the extension's, it moves the drops too)
        self.front += (float(c.get("gust_front", 0.0)) - self.front) * (1 - np.exp(-dt / 1.5))
        gust = min(1.0, gust + 0.8 * self.front)
        # base: breathing over half a minute or so; next to nothing while the
        # wind is calm (user: still audible), grows with the wind setting
        self.breath += (0.5 - self.breath) * dt / 25.0 + rng.normal(0, 0.12) * np.sqrt(dt / 25.0)
        self.breath = min(1.0, max(0.0, self.breath))
        base = (0.2 * wind * wind + 0.08 * storm) * (0.6 + 0.8 * self.breath)
        lv = base + gust
        l0 = lv if self.level is None else self.level
        self.level = lv
        ramp = np.linspace(l0, lv, BLOCK, dtype=np.float32)[:, None]
        idx = (self.pos + np.arange(BLOCK)) % self.LOOP
        self.pos = (self.pos + BLOCK) % self.LOOP
        self.t += dt
        sig = self.low[idx] * ramp + self.high[idx] * (0.6 * ramp * ramp)
        return sig, gust


def thunder_clap(dist, rng, sec=12.0):
    """Synthesized thunder. dist 0 = right overhead: a sharp crack, then the
    rolls; 1 = far away: only a low, slow rumble."""
    n = int(sec * SR)
    t = np.arange(n) / SR
    rolls = sorted(rng.uniform(0.0, 3.5 + 2 * dist, 5 + rng.integers(0, 3)))
    env = np.zeros(n)
    for i, r0 in enumerate(rolls):
        a = rng.uniform(0.4, 1.0) * (1.0 if i else 1.3)
        u = np.clip(t - r0 - 0.15 * (1 - dist), 0, None)
        env += a * (1 - np.exp(-u / (0.08 + 0.5 * dist))) * np.exp(-u / (rng.uniform(0.8, 2.2) * (1 + dist)))
    env /= env.max()

    def nz(lo, hi, tilt, m=n):
        x = shape(rng.standard_normal((m, 2)), lo, hi, tilt=tilt)
        return x / (np.abs(x).max() + 1e-9)
    x = (nz(25, 110 + 140 * (1 - dist), -6) + 0.5 * (1 - 0.8 * dist) * nz(90, 500 + 1500 * (1 - dist), -3)) * env[:, None]
    if dist < 0.5:                       # the crack
        cn = int(0.6 * SR)
        tc = np.arange(cn) / SR
        crack = nz(300, 9000, -1, cn) * np.exp(-tc / 0.12)[:, None]
        sp = np.zeros((cn, 2))
        sp[rng.integers(0, int(0.35 * SR), 120)] = rng.standard_normal((120, 2)) * 4
        crack += shape(sp, 500, 8000) * np.exp(-tc / 0.2)[:, None]
        x[:cn] += crack / (np.abs(crack).max() + 1e-9) * 0.9 * (1 - 2 * dist)
    x = shape(x, 20, 9000 - 7500 * dist)
    x *= np.linspace(1, 0, n)[:, None] ** 0.5      # no hard end
    return (x / (np.abs(x).max() + 1e-9) * (1.0 - 0.6 * dist)).astype(np.float32)


def glass(x):
    """Heard from inside behind a (double-glazed) window: the pane lets the
    rumble through but swallows more the higher it gets (transmission loss
    rises ~5-6 dB per octave above ~150 Hz)."""
    n = x.shape[0]
    f = np.maximum(np.fft.rfftfreq(n, 1 / SR), 1.0)
    pts_f = [31, 100, 250, 500, 1000, 2000, 4000, 8000, 16000]
    pts_db = [2, 0, -3, -7, -13, -18, -20, -28, -40]
    g = 10 ** (np.interp(np.log(f), np.log(pts_f), pts_db) / 20)
    return np.fft.irfft(np.fft.rfft(x, axis=0) * g[:, None], n=n, axis=0)


def far_away(x, km, rng):
    """A near clap heard from km away: the air eats the highs (~5 dB/km at
    1 kHz, rising ~f^1.3), the crack is gone, and the sound from the long,
    zigzag channel arrives spread out over a second or two (longer rumble)."""
    spread = int((0.6 + 0.25 * km) * SR)
    n = x.shape[0] + spread
    k = np.zeros(spread)
    pos = rng.integers(0, spread, 40)
    k[pos] = rng.exponential(1.0, 40) * np.exp(-pos / spread * 2.0)
    k[0] = 1.0
    y = np.stack([np.fft.irfft(np.fft.rfft(x[:, c], n) * np.fft.rfft(k, n), n) for c in (0, 1)], 1)
    f = np.fft.rfftfreq(n, 1 / SR)
    g = 10 ** (-(5.0 * km * (f / 1000.0) ** 1.3) / 20)
    y = np.fft.irfft(np.fft.rfft(y, axis=0) * g[:, None], n=n, axis=0)
    return y * np.linspace(1, 0, n)[:, None] ** 0.3


def clap_pools(claps, rng):
    """near / mid / far versions, all as heard behind the window. From
    recordings (a near clap, outdoors) or, without any, synthesized."""
    pools = {"near": [], "mid": [], "far": []}

    def resample(a, speed):
        idx = np.arange(0, len(a) - 1, speed)
        return np.stack([np.interp(idx, np.arange(len(a)), a[:, c]) for c in (0, 1)], 1)
    for a in claps:
        # Every strike its own: one recording becomes 8 strikes. Slower = a
        # bigger, deeper one; some get a second roll from further along the
        # channel (only its rumble, the crack is not doubled); more or less
        # low rumble. The character of the recording stays.
        for speed in np.linspace(0.84, 1.16, 8):
            v = resample(a, speed * rng.uniform(0.98, 1.02))
            if rng.random() < 0.6:
                d = int(rng.uniform(0.5, 2.5) * SR)
                w = shape(resample(a, speed * rng.uniform(0.9, 1.1)), None, 400) * rng.uniform(0.25, 0.55)
                y = np.zeros((max(len(v), d + len(w)), 2))
                y[:len(v)] += v
                y[d:d + len(w)] += w
                v = y
            v = v + rng.uniform(-0.3, 0.3) * shape(v, None, 200)
            for name, km, lvl in (("near", 0, 1.0), ("mid", 2.5, 0.55), ("far", 7.0, 0.3)):
                y = glass(far_away(v, km, rng) if km else v)
                pools[name].append((speed, (y / (np.abs(y).max() + 1e-9) * lvl).astype(np.float32)))
    for name in pools:   # biggest (slowest) first: right overhead uses the first third
        pools[name] = [y for _, y in sorted(pools[name], key=lambda e: e[0])]
    if not claps:
        for i in range(6):
            d = rng.uniform(0.03, 0.3) if i % 2 == 0 else rng.uniform(0.55, 0.9)
            y = glass(thunder_clap(d, rng))
            pools["near" if i % 2 == 0 else "far"].append((y / (np.abs(y).max() + 1e-9) * (1.0 if i % 2 == 0 else 0.4)).astype(np.float32))
        pools["mid"] = pools["far"]
    # each entry -> (samples, onset): where the clap becomes audible (the
    # first sample at 10 % of its peak), so thunder can be timed to it
    for name in pools:
        pools[name] = [(y, int(np.argmax(np.abs(y).max(1) > 0.1 * np.abs(y).max()))) for y in pools[name]]
    return pools


def sound_delay(km):
    """Seconds from a strike km away to its thunder: sound travels 343 m/s."""
    return km / 0.343


class Player:
    WIND_GAIN = 0.35   # a full gust at the default volume ~ the heavy rain's roar

    def __init__(self, cfg):
        self.cfg = cfg
        self.loops = {}
        for layer, prefix in LOOPS.items():
            fs = files(prefix)
            a = decode(random.choice(fs)) if fs else None
            if a is not None:
                self.loops[layer] = [make_loop(a), random.randrange(len(a) // 2)]
        # no recording for rain or patter: compute them live
        self.synth = RainSynth() if not ("rain" in self.loops and "patter" in self.loops) else None
        self.wind = Wind(np.random.default_rng())
        self.claps = [c for c in (decode(f) for f in files("thunder")) if c is not None]
        # near/mid/far versions behind the window, built in the background
        self.pools = None
        threading.Thread(target=lambda: setattr(self, "pools", clap_pools(self.claps, np.random.default_rng())),
                         daemon=True).start()
        log("loaded loops:", ", ".join(self.loops) or "none", "| synth:", "yes" if self.synth else "no",
            "| thunder claps:", len(self.claps))
        self.gain = {k: 0.0 for k in list(LOOPS) + ["fade"]}
        self.t = 0.0
        self.next_strike = None
        self.thunder_now = None
        self.pending = []     # (start_time, clap, gain, pan)
        self.t0 = None        # wall clock (time.time()) at which player time 0 is heard
        self.active = []      # [clap, pos, gain, pan]

    def _schedule(self, c, paused):
        # Thunder normally comes from the extension's storms: it counts up
        # thunder_now when a clap is due (the lightning already happened).
        # frequency > 0 adds own random claps with a flash, as before.
        th = c["thunder"]
        freq = float(th.get("frequency", 0))
        forced = self.thunder_now is not None and c.get("thunder_now", 0) != self.thunder_now
        self.thunder_now = c.get("thunder_now", 0)
        if freq <= 0:
            self.next_strike = float("inf")
        elif self.next_strike is None or self.next_strike == float("inf"):
            self.next_strike = self.t + random.expovariate(1.0 / (8.0 + 112.0 * (1.0 - freq)))
        if paused or not th["on"] or not self.pools:
            return
        if forced:
            # the extension's bolt: it says when and how far away it struck
            strength = float(c.get("thunder_strength", 0.7))
            km = float(c.get("thunder_km", 9.0 * (1.0 - strength)))
            at = float(c.get("thunder_at", 0)) or time.time()
            heard = at + sound_delay(km)                 # wall clock
            start = heard - (self.t0 if self.t0 is not None else time.time() - self.t)
        elif self.t >= self.next_strike:
            strength = random.uniform(0.2, 1.0)
            km = 9.0 * (1.0 - strength)
            print("FLASH %.2f" % strength, flush=True)
            start = self.t + sound_delay(km)
            self.next_strike = self.t + random.expovariate(1.0 / (8.0 + 112.0 * (1.0 - freq)))
        else:
            return
        pool = self.pools["near" if km < 1.5 else "mid" if km < 4.5 else "far"]
        if km < 0.7:
            pool = pool[:max(1, len(pool) // 3)]     # right overhead: only the biggest strikes
        clap, onset = random.choice(pool)
        # start so that the clap's onset lands on its moment (or now, if late)
        self.pending.append((max(self.t, start - onset / SR), clap, 4.0 * (0.3 + 0.7 * strength), random.uniform(-0.5, 0.5)))

    def block(self):
        c = self.cfg
        paused = bool(c["paused"])
        out = np.zeros((BLOCK, 2), dtype=np.float32)
        k = 1.0 - np.exp(-BLOCK / SR / 0.4)      # ~0.4 s volume smoothing
        self.gain["fade"] += ((0.0 if paused else 1.0) - self.gain["fade"]) * k
        inten = 0.45 + 0.55 * float(c["intensity"])
        for layer, st in self.loops.items():
            L = c[layer]
            target = float(L["volume"]) * (inten if layer in ("rain", "patter") else 1.0) if L["on"] else 0.0
            g0 = self.gain[layer]
            self.gain[layer] = g0 + (target - g0) * k
            buf, pos = st
            idx = (pos + np.arange(BLOCK)) % len(buf)
            ramp = np.linspace(g0, self.gain[layer], BLOCK, dtype=np.float32)[:, None]
            out += buf[idx] * ramp
            st[1] = (pos + BLOCK) % len(buf)
        wsig, gust = self.wind.block(c)
        if "wind" not in self.loops:
            L = c["wind"]
            g0 = self.gain["wind"]
            self.gain["wind"] = g0 + ((float(L["volume"]) if L["on"] else 0.0) - g0) * k
            out += wsig * self.WIND_GAIN * np.linspace(g0, self.gain["wind"], BLOCK, dtype=np.float32)[:, None]
        if self.synth:
            patter, wash = self.synth.block(rain_amt(float(c["intensity"])), gust)
            for layer, sig in (("patter", patter), ("rain", wash)):
                if layer in self.loops:
                    continue
                L = c[layer]
                g0 = self.gain[layer]
                self.gain[layer] = g0 + ((float(L["volume"]) if L["on"] else 0.0) - g0) * k
                out += sig * np.linspace(g0, self.gain[layer], BLOCK, dtype=np.float32)[:, None]

        self._schedule(c, paused)
        end = self.t + BLOCK / SR
        for p in [p for p in self.pending if p[0] < end]:
            self.pending.remove(p)
            # sample-exact start inside this block (negative position = not yet)
            self.active.append([p[1], -int(max(0.0, p[0] - self.t) * SR), p[2], p[3]])
        tv = float(c["thunder"]["volume"]) if c["thunder"]["on"] else 0.0
        for a in self.active:
            clap, pos, g, pan = a
            seg = clap[max(pos, 0):pos + BLOCK]
            o = max(-pos, 0)
            panv = np.array([1.0 - max(pan, 0.0), 1.0 + min(pan, 0.0)], dtype=np.float32)
            out[o:o + len(seg)] += seg * g * tv * panv
            a[1] = pos + BLOCK
        self.active = [a for a in self.active if a[1] < len(a[0])]

        # the slider's 100 % = what used to be 25 % (user: full volume was far too loud)
        out *= 0.25 * float(c["master"]) * self.gain["fade"]
        out = np.tanh(out * 1.1) / 1.1            # soft limit instead of clipping
        self.t += BLOCK / SR
        return (out * 32767.0).astype(np.int16).tobytes()


def run_live(cfg_path):
    cfg = load_config(cfg_path, json.loads(json.dumps(DEFAULTS)))
    player = Player(cfg)
    proc = subprocess.Popen(["pw-play", "--rate", str(SR), "--channels", "2", "--format", "s16", "-"],
                            stdin=subprocess.PIPE)
    stop = [False]
    signal.signal(signal.SIGTERM, lambda *a: stop.__setitem__(0, True))
    signal.signal(signal.SIGINT, lambda *a: stop.__setitem__(0, True))
    parent = os.getppid()   # user systemd is a subreaper, so an orphan's ppid isn't always 1
    # Keep the pipe to pw-play short (4 blocks, ~0.17 s; enough slack for
    # numpy hiccups), so thunder can be timed to the strike. latency = the
    # pipe plus pw-play's own buffer and the device (measured).
    pipe = BLOCK * 4 * 4
    try:
        import fcntl
        pipe = fcntl.fcntl(proc.stdin.fileno(), 1031, pipe)   # F_SETPIPE_SZ
    except Exception:
        pipe = 65536
    latency = pipe / 4 / SR + 0.1
    mtime = None
    try:
        while not stop[0] and os.getppid() == parent and proc.poll() is None:
            try:
                m = os.stat(cfg_path).st_mtime
            except OSError:
                m = mtime
            if m != mtime:
                mtime = m
                player.cfg = load_config(cfg_path, player.cfg)
            proc.stdin.write(player.block())
            proc.stdin.flush()
            # the end of what was just written is heard after `latency`:
            # wall clock of player time 0 (follows drift, jumps after a stall)
            t0 = time.time() + latency - player.t
            player.t0 = t0 if player.t0 is None or abs(t0 - player.t0) > 0.15 else player.t0 + (t0 - player.t0) * 0.05
    except (BrokenPipeError, OSError):
        pass
    finally:
        try:
            proc.stdin.close()
        except Exception:
            pass
        proc.terminate()


def run_render(cfg_path, out_path, seconds):
    player = Player(load_config(cfg_path, json.loads(json.dumps(DEFAULTS))))
    with wave.open(out_path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SR)
        for _ in range(int(seconds * SR / BLOCK)):
            w.writeframes(player.block())


if __name__ == "__main__":
    if len(sys.argv) >= 5 and sys.argv[2] == "--render":
        run_render(sys.argv[1], sys.argv[3], float(sys.argv[4]))
    elif len(sys.argv) >= 2:
        run_live(sys.argv[1])
    else:
        print(__doc__)
        sys.exit(2)
