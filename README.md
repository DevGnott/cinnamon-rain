# cinnamon-rain

Rain on your window, for the Cinnamon desktop (Linux Mint). An extension plus
a small quick-settings desklet.

- **Rain on glass:** drops land, grow, merge, hang, slide in fits and starts,
  break apart and wipe a clear path through the fogged pane. You look out
  from the inside, so the drops refract the wallpaper behind them.
- **Desktop only or over all windows:** in the second mode the drops also lie
  over your windows.
- **Roofs:** while it rains, every window gets a slim roof (it folds away a
  minute after the rain); `Super+U` takes it off or puts it back for the
  focused window. Rain collects on it, runs off both ends, down the window's
  sides and falls from its bottom corners. The window itself stays dry, and
  a window in front hides the roofs behind it.
- **Weather:** rain always, never, or changing by itself: dry and rainy
  spells come and go, and amount and wind drift slowly while it rains.
  "Natural" has long spells (mostly near your settings, now and then hours of
  rain or only ten minutes); "lots of change" swaps showers, storms and sun
  quickly. With the anchor on
  they stay near your settings; with it off they wander freely, from nothing
  to a downpour. The pane fogs up the longer and harder it rains, and clears
  again when it stops.
- **Time of day:** the light outside follows the clock: dark and bluish at
  night, warm when the sun is low (latitude setting, longitude from the time
  zone).
- **Showers:** some rainy spells come as shower cells that pass one after
  another, each with a gust front just before it.
- **Sun after the rain:** the sun comes out, drops glint, the pane dries and
  clears; now and then a rainbow.
- **Thunderstorms:** dark storm clouds drift in with the wind along the top of
  the screen, then comes rain at twice the 100 % amount, lightning inside the
  clouds and now and then a visible bolt. Thunder follows each flash.
- **Wind** from either side, with gusts: slants the falling rain and pushes
  sliding drops sideways.
- **Ambilight**: a window playing video lights up the wallpaper around it in the colours at the picture's edges; raindrops and fog catch the light.
- **Sound** computed live from the weather: single drops in light rain, a dull rush in a downpour, wind that swells with the gusts. Thunder needs your own recordings; they can replace the other layers too.

The settings and the desklet are in German.

## Requirements

- Cinnamon 6.x on X11 (the Wayland session is not supported: the renderer draws into X11 windows)
- To build the renderer: `gcc`, `pkg-config`, `libgtk-3-dev`, `libepoxy-dev`, `libxrender-dev`
- For sound (optional): `python3`, `python3-numpy`, `ffmpeg`, PipeWire (`pw-play`)

## Install

```bash
sudo apt install gcc pkg-config libgtk-3-dev libepoxy-dev libxrender-dev
git clone https://github.com/DevGnott/cinnamon-rain.git
cd cinnamon-rain
sh cinnamon-rain/rainglass/build.sh
ln -s "$PWD/cinnamon-rain" ~/.local/share/cinnamon/extensions/
ln -s "$PWD/cinnamon-rain-quick" ~/.local/share/cinnamon/desklets/
```

Then enable **Regen am Fenster** under *System Settings → Extensions* and add
**Regen – Schnelleinstellungen** under *System Settings → Desklets*.

## Usage

The desklet shows the weather like a weather app: the current conditions,
rain, wind and fog, and a forecast for the next 30 minutes (in changing
weather it is real: the next spell is planned ahead). In changing weather,
"Wetter lenken" nudges it: clear up, less, more, or a storm. It is not a
setting: the weather turns that way at its own pace (a storm takes several
minutes to pull away, light rain a couple) and then carries on by itself. "Wetter einstellen" opens the
controls: it switches the effect on and off, toggles sound, "over all
windows" and the weather mode, and has sliders for amount, fog,
volume and wind (middle = calm). The gear opens all settings.

`Super+U` toggles a roof over the focused window (only in "over all windows"
mode; the key can be changed in the settings).

Rain, patter and wind are computed live, no files needed. For thunder, or to
use recordings instead, put them into `cinnamon-rain/sounds/`; see the
[README there](cinnamon-rain/sounds/README.md).

## How it works

- `cinnamon-rain/extension.js` is the controller: settings, weather, the
  roof hotkey, and it starts the renderer and the sound player.
- `rainglass/rainglass.c` is the renderer (GTK3 + OpenGL 3.3). The drop
  simulation runs on the CPU; drops are summed into a height map on the GPU,
  and a final pass refracts the blurred wallpaper through it. It draws into a
  desktop-level window below the desktop icons, and with `--above` into a
  second, click-through window over all windows. The extension controls it
  over stdin (`CFG`, `PAUSE`, `FLASH`, `WINS`, `ROOFS`).
- `rainsound.py` computes the rain sound (or mixes recordings) and streams it to `pw-play`.
- The effect pauses while a game runs fullscreen.

## Power use

This is not a light effect: it re-renders the whole desktop with real drops
many times a second. Measured on an RTX 3080 with a 1080p + 4K + 1080p setup
(an 11520x2160 X screen), at the default 20 fps:

- **Rain or a storm:** about 30-40 W extra GPU power, about 1 % CPU
- **Dry pane, nothing moving:** it drops to 4 fps and costs little
- **Fullscreen game:** the effect pauses
- **Above 20 fps** the GPU clocks up and the cost grows a lot

On a laptop on battery, switch it off or set the weather to "Aus" (the pane dries and it idles).

## License

MIT
