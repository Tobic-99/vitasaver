# VitaSaver

A screensaver plugin for PS Vita / PS TV (taiHEN kernel plugin, `.skprx`).

![The six effects](preview.png)

When the Vita sits on the home screen with nothing touched for 30 seconds, VitaSaver covers
the screen with an animated visualization. It shows for as long as the standby time you set in
**Settings → Power Save Settings**, fades out, and then the Vita goes to sleep as usual.

* Starts only when **no game or app is open**, not even in the background. Close apps on
  the LiveArea first.
* Never starts while the Vita is asleep or its screen is off.
* Apps get none of your input while it shows, including the press that closes it.
* With standby set to **Off**, it keeps showing until you touch the Vita.

## Effects

Six effects, written from scratch for the Vita:

| Setting value  | Effect |
|----------------|--------|
| `neouniverse`  | Morphing 3D particle shapes (sphere, torus, galaxy, helix, lattice) flying through space |
| `xoo`          | Kaleidoscope spectrum mandala pulled into the centre |
| `waves`        | Through the Waves: layered sine ribbons rising like spray |
| `warp`         | Flying through a starfield at hyperspace speed |
| `swirl`        | Glowing ribbons dissolving into a liquid whirlpool |
| `veins`        | Pulsing red organic tunnel |

Each effect fades in when it starts, and the picture fades out over the last 2 seconds before
the Vita sleeps.

## Controls

While the screensaver is showing:

| Input                           | Action |
|---------------------------------|--------|
| **L**                           | Previous effect (your choice is saved) |
| **R**                           | Next effect (your choice is saved) |
| Any other button or stick       | Close the screensaver |
| Front or back touch             | Close the screensaver |

To turn L / R switching off, set `lr_switch=0` (L and R then close it like any other button).

## Install

1. Download `vitasaver.skprx` from the release.
2. Copy it to `ur0:tai/` on the Vita (VitaShell: FTP or USB).
3. Add it under `*KERNEL` in `ur0:tai/config.txt`:
   ```
   *KERNEL
   ur0:tai/vitasaver.skprx
   ```
   If `ux0:tai/config.txt` exists, taiHEN uses that one instead, so edit that file.
4. Reboot.

To uninstall, delete the line from `config.txt` and reboot.

## Settings

The first boot creates `ux0:data/vitasaver/config.txt`. Edit it with VitaShell. Changes are
picked up the next time the screensaver starts, with no reboot needed.

| Setting          | Default   | What it does |
|------------------|-----------|--------------|
| `idle_seconds`   | `30`      | Seconds without input before the screensaver starts |
| `saver_seconds`  | `auto`    | How long it shows. `auto` = the standby time set in Settings (Off = until you touch it), or a number of seconds |
| `after`          | `sleep`   | What happens when the time is up: `sleep`, `screen_off` or `nothing` |
| `visualization`  | `rotate`  | `rotate` = next effect each time it starts; `cycle` = change effect every `cycle_seconds` while it shows; `random`; or one effect name from the table above |
| `next_effect`    | `0`       | For `rotate`: the effect shown next, 0-5 in the order above (kept up to date) |
| `cycle_seconds`  | `60`      | Seconds per effect with `visualization=cycle` |
| `quality`        | `high`    | `high` = drawn at 720x408, `medium` = 640x368 (both scaled to the screen by the display), `low` = 480x272 (fastest) |
| `fps`            | `30`      | Frame rate cap, 10-60. Lower uses less battery. The plugin always leaves the system time to run |
| `lr_switch`      | `1`       | `1` = L / R switch effects while it shows |
| `respect_apps`   | `1`       | `1` = wait while an app keeps the screen on (video players), and turn the screen off instead of sleeping while an app blocks standby (music, downloads) |
| `block_input`    | `1`       | `1` = apps get no buttons or touch while it shows, nor the press that closes it |
| `skip_apps`      | `1`       | `1` = only start when no game or app is open at all; `0` = start anywhere |
| `draw`           | `overlay` | `overlay` = own screen layer (default); `paint` = draw over the app's frames (use it if `overlay` shows nothing) |

To try it quickly, set `idle_seconds=10` and `saver_seconds=30`.

## Log

Each boot writes a short `ux0:data/vitasaver/log.txt`. It records when the screensaver
started (which effect and size), what closed it, when the time ran out, and any error,
such as a hook that could not be installed.

## Notes

* The effects don't react to music, because the Vita gives plugins no system-wide audio
  feed. They pulse to a built-in beat instead.
* While it shows, it holds off the Vita's own auto-dim and auto-standby, then puts the Vita
  to sleep itself at the end.
* `draw=paint` covers apps with 32-bit framebuffers only, which is almost all of them.
* As with any kernel plugin, keep a way to recover (for example Ensō's recovery menu, or
  being able to reach VitaShell) before you install it.

## Build

Requires [VitaSDK](https://vitasdk.org).

```bash
export VITASDK=/usr/local/vitasdk      # wherever yours is
export PATH=$VITASDK/bin:$PATH
mkdir build && cd build
cmake ..
make
```

That produces `build/vitasaver.skprx`.

## Credits

* **Tobic-99**: VitaSaver.
* **Team Molecule** (yifanlu, Davee, Proxima, xyz): HENkaku and taiHEN, which make kernel plugins possible.
* **The VitaSDK team and contributors**: the toolchain and headers used to build it.
* **NeoUniverse, Xoo and Through the Waves**: the visualizations for Winamp / Sonique / AIMP
  that inspired three of the effects. Credit for those ideas goes to their original authors.
  VitaSaver contains none of their code or artwork.
* **TheFloW**: VitaShell, used to install and configure it.

## Version

**1.0**: first release.
