#!/usr/bin/env python3
"""Rain ambience player for the cinnamon-rain extension.

Plays real recordings from the sounds/ folder next to this script:
  rain*    steady rain        (loop)
  window*  rain on the window (loop)       -> "patter" in the config
  drip*    drips              (loop)
  wind*    wind               (loop)
  thunder* thunder claps      (one-shots, when the extension's storm calls for one)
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


class Player:
    def __init__(self, cfg):
        self.cfg = cfg
        self.loops = {}
        for layer, prefix in LOOPS.items():
            fs = files(prefix)
            a = decode(random.choice(fs)) if fs else None
            if a is not None:
                self.loops[layer] = [make_loop(a), random.randrange(len(a) // 2)]
        self.claps = [c for c in (decode(f) for f in files("thunder")) if c is not None]
        log("loaded loops:", ", ".join(self.loops) or "none", "| thunder claps:", len(self.claps))
        self.gain = {k: 0.0 for k in list(LOOPS) + ["fade"]}
        self.t = 0.0
        self.next_strike = None
        self.thunder_now = None
        self.pending = None   # (start_time, clap, gain, pan)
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
        if paused or not th["on"] or not self.claps or self.pending:
            return
        if forced:
            strength = float(c.get("thunder_strength", 0.7))
            delay = 0.0
        elif self.t >= self.next_strike:
            strength = random.uniform(0.2, 1.0)
            print("FLASH %.2f" % strength, flush=True)
            delay = 0.3 + (1.0 - strength) * 2.7     # far away: later and quieter
            self.next_strike = self.t + random.expovariate(1.0 / (8.0 + 112.0 * (1.0 - freq)))
        else:
            return
        clap = random.choice(self.claps)
        if strength < 0.5:
            # far away: muffled (the highs die out over distance) and quiet
            k = int(8 + 120 * (0.5 - strength))
            cs = np.cumsum(np.vstack([np.zeros((k, clap.shape[1]), clap.dtype), clap]), axis=0)
            clap = ((cs[k:] - cs[:-k]) / k).astype(np.float32)
        self.pending = (self.t + delay, clap, 0.1 + 0.9 * strength, random.uniform(-0.5, 0.5))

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

        self._schedule(c, paused)
        if self.pending and self.t >= self.pending[0]:
            _, clap, g, pan = self.pending
            self.active.append([clap, 0, g, pan])
            self.pending = None
        tv = float(c["thunder"]["volume"]) if c["thunder"]["on"] else 0.0
        for a in self.active:
            clap, pos, g, pan = a
            seg = clap[pos:pos + BLOCK]
            panv = np.array([1.0 - max(pan, 0.0), 1.0 + min(pan, 0.0)], dtype=np.float32)
            out[:len(seg)] += seg * g * tv * panv
            a[1] = pos + BLOCK
        self.active = [a for a in self.active if a[1] < len(a[0])]

        out *= float(c["master"]) * self.gain["fade"]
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
    mtime, last_poll = None, -1.0
    try:
        while not stop[0] and os.getppid() == parent and proc.poll() is None:
            if player.t - last_poll >= 0.3:
                last_poll = player.t
                try:
                    m = os.stat(cfg_path).st_mtime
                except OSError:
                    m = mtime
                if m != mtime:
                    mtime = m
                    player.cfg = load_config(cfg_path, player.cfg)
            proc.stdin.write(player.block())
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
