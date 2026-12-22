# joyride — macOS Apple Silicon (Metal) & Modernized Edition

A native **Apple Silicon (`arm64`) macOS** fork of [joyride](https://github.com/Txukie/joyride): a static recompilation of *Grand Theft Auto* (1997), *GTA: London 1969*, *GTA: London 1961*, and *Grand Theft Auto 2* into portable C, rendered natively through **SDL3** and **Apple Metal (`SDL_GPU`)**, paired with an optional modernization suite inspired by *GTA: Chinatown Wars*.

> [!IMPORTANT]
> **No game code, executables, or copyrighted assets are included in this repository.**
> You must supply your own copy of the game (Rockstar Classics 2002 release, Steam, or original disc data). The game executable is statically lifted to C into the git-ignored `gen/` directory and compiled locally on your Mac.

> [!WARNING]
> **Experimental / Work in Progress — Help Wanted!**
> This fork builds, runs, and is playable — it has been played through **Liberty City Chapter 1 of *Grand Theft Auto*** (and into Chapter 2) on Apple Silicon macOS with a DualShock 4 controller.
>
> However, **a large portion of the codebase and games remain lightly tested or untested**, including later chapters (San Andreas, Vice City), *GTA: London 1969*, *GTA: London 1961*, *GTA 2*, network multiplayer, and edge cases across the new modernization systems. **Expect bugs and rough edges.** Feedback, playtest notes, bug reports, and pull requests are actively welcome to help get everything straightened out!

---

## Attribution & Upstream

This project is a macOS-focused modernization fork of **[Txukie/joyride](https://github.com/Txukie/joyride)**, created by **Alberto de Tena** under the [MIT License](LICENSE), built on **[sp00nznet/pcrecomp](https://github.com/sp00nznet/pcrecomp)**'s x86-to-C static recompiler and `win32hle` layer.

All credit for the core binary lifting pipeline, DirectDraw / Miles Sound System / Smacker / DirectPlay HLE layer, frame interpolation foundation, save/retry framework, and launcher goes to Alberto de Tena and the `pcrecomp` contributors.

This repository documents **Apple Silicon macOS** builds and the features specific to this fork. For upstream documentation or other platforms, see [Txukie/joyride](https://github.com/Txukie/joyride).

---

## What This Fork Adds

Every modernization option below can be toggled live in the **`F1` (`L3+R3` / `PS` button)** settings menu so purists can revert any system back to 1997 rules at any time.

### Native Apple Silicon & Metal GPU Rendering
- **Native Metal `SDL_GPU` pipeline (`src/platform/shaders_msl.h`):** Embedded Metal Shading Language (MSL) shaders tuned for Apple Silicon (`-mcpu=apple-m1`) with zero external shader compiler required.
- **Texture Upscaling & Filtering:** Live toggle between `xBR`, `Sharp-HD`, `bilinear`, and `sharp` (nearest).
- **City Lighting (`F3`):** Classic `daylight`, `dusk + headlights`, and `night + headlights` with dynamic vehicle headlights, glowing brake lights, and flashing police sirens on Metal.
- **Stackable 3dfx Voodoo + CRT Pipeline (`F4` / `Shift+F4`):** Optional 16-bit RGB565 3dfx Glide RAMDAC emulation that stacks cleanly with `scanlines`, `Trinitron`, and curved `arcade CRT` shaders.
- **MacBook & TV Display Modes:** Streamlined full-screen scaling presets (`Auto Full Screen`, `1x`/`2x`/`3x` render scale, `2560×1600` MacBook `16:10`, `1920×1080` TV `16:9`, `Classic 4:3`), live `FOV` zoom control, and an **AirPlay / TV mode** (locked `60 Hz` low-lag pacing with `4:2:0` chroma-safe CRT filtering).
- **3D Camera & Readability:** Chinatown Wars–style oblique 3D camera pitch (`12°` / `18°` or classic vertical), velocity look-ahead, steady speed zoom (no 1997 camera pumping), automatic GPU roof/wall cutaway when driving inside garages or under overpasses, map ambient occlusion, and underpass X-ray silhouettes.

### Navigation, HUD & Diegetic 1997 Belt Pager
- **Corner Radar & Poster City Map (`Touchpad` / `Share` / `M`):** Live circular corner radar plus pan/zoom full-city map with custom GPS pins, district labels, and discovered Pay 'n' Spray / shop icons.
- **Real-Time A* Road GPS:** Pathfinds along actual drivable roads and projects translucent street turn chevrons directly onto intersections.
- **1997 LCD Belt Pager (`R3` / `F9`):** Persistent mission briefing log, Taxi Express / Trip Skip fast-travel, full manual radio tuner, and active timer cards showing why a timer started and what to do.
- **HUD & Audio Fixes:** Chapter score goal & jobs counter, live vehicle damage gauge, oncoming train warnings, Rockstar Classics swapped WAV music track fix, **Custom FM** user radio station, and tamed/shortened 1997 car alarms.

### Modern Controls, Driving & Combat
- **Modern Vehicle Handling (`F1 → Car handling`):** Continuous proportional analog steering with speed sensitivity, full-time wheel self-centering, optional `screen-relative` ("point-and-drive") or `hood` steering with road-grid assist, smart `L2` brake-then-reverse, arcade lateral grip (loose when handbraking), and collision spinout damping.
- **Twin-Stick Combat & Aim Assist:** 360° aiming with threat-priority smart lock-on, laser sight, Rocket Launcher blast-radius ring, 6-wedge radial weapon wheel (`L1`), and DualShock 4 rumble + wanted-level/health lightbar feedback.
- **Gameplay, Saves & Restored Cut Content:**
  - Persistent chapter saves and mid-mission sub-phone retry checkpoints (with full 210-trigger state persistence and automatic payphone hub healing on older saves).
  - `2x` mission/event timers on short timed tasks (`< 3 min`), forgiving *Busted* penalties, optional **5-heart health** with fire-extinguish roll, and Burnout-style **police cruiser takedowns** that drop wanted heads.
  - Restored cut GTA 1 **Firebomb** weapon, restored **San Andreas trams**, breakable street poles/props, texture/data mod folder support, and live **`F1` cheat toggles** (disabled in network games).

---

## Building on macOS (Apple Silicon)

### Quick Start (Automated Script)

Clone with submodules (or extract the `*-source-full.tar.gz` archive from the [Releases](https://github.com/iNdioNicarao/joyride/releases) page, which already includes `external/pcrecomp`), then run the automated setup, lift, and Metal build script pointing at your own game installer or folder:

```bash
git clone --recursive https://github.com/iNdioNicarao/joyride.git
cd joyride
./tools/macos-quickstart.sh --gta1 "/path/to/GTAINSTALLER.exe"
```

Optional flags `--london1969`, `--london1961`, `--gta2`, and `--skip-brew` are also supported (`./tools/macos-quickstart.sh --help`). Prefer running each step yourself? Follow the manual build steps below.

### 1. Prerequisites

Install Xcode Command Line Tools (`xcode-select --install`) and Homebrew packages:

```bash
brew install cmake ninja pkgconf sdl3 sdl3_ttf ffmpeg libarchive

# Optional — only needed if you want the graphical Qt Quick launcher
# (the command-line installer joyride-setup builds without Qt):
brew install qt
```

### 2. Clone & Set Up the Python Lifting Environment

```bash
git clone --recursive https://github.com/iNdioNicarao/joyride.git
cd joyride
python3 -m venv .venv
.venv/bin/pip install -r tools/requirements.txt
```

### 3. Install Your Own Game Files

Build the setup utility (and optional GUI launcher) to unpack your installers/discs into `~/.local/share/joyride/games/`:

```bash
cmake -S launcher -B build-launcher -G Ninja \
  -DCMAKE_PREFIX_PATH="/opt/homebrew/opt/libarchive;/opt/homebrew"
cmake --build build-launcher
```

Then either run `./build-launcher/joyride-launcher` (if Qt 6 is installed), or install from the terminal:

```bash
# Grand Theft Auto (Rockstar Classics GTAINSTALLER.exe or an install folder holding WINO/ & GTADATA/):
./build-launcher/joyride-setup install gta1 "/path/to/GTAINSTALLER.exe_or_install_folder"

# Optional — GTA: London 1969 (BIN/CUE image, ISO, or mounted disc; requires GTA 1 installed first):
./build-launcher/joyride-setup install london1969 "/path/to/London1969.cue_or_disc"

# Optional — GTA: London 1961 (GTAL1961.EXE; requires London 1969):
./build-launcher/joyride-setup install london1961 "/path/to/GTAL1961.EXE"

# Optional — Grand Theft Auto 2 (install folder holding gta2.exe):
./build-launcher/joyride-setup install gta2 "/path/to/GTA2_folder"
```

### 4. Lift & Compile

**Grand Theft Auto (also runs London 1969 & London 1961):**

```bash
./tools/lift.sh "$HOME/.local/share/joyride/games/gta1/install/WINO/Grand Theft Auto.exe"
cmake -S . -B build -G Ninja
cmake --build build -j8
```

Run:

```bash
# Grand Theft Auto:
./build/joyride "$HOME/.local/share/joyride/games/gta1/install"

# GTA: London 1969 / London 1961 (separate saves & maps via JOYRIDE_PROFILE):
JOYRIDE_PROFILE=london1969 ./build/joyride "$HOME/.local/share/joyride/games/london1969/play"
JOYRIDE_PROFILE=london1961 ./build/joyride "$HOME/.local/share/joyride/games/london1961/play"
```

**Grand Theft Auto 2 (optional, separate build):**

```bash
.venv/bin/python tools/lift.py "$HOME/.local/share/joyride/games/gta2/gta2.exe"
cmake -S . -B build-gta2 -G Ninja -DJOYRIDE_GEN_DIR="$PWD/gen/gta2/recomp"
cmake --build build-gta2 -j8
./build-gta2/joyride "$HOME/.local/share/joyride/games/gta2"
```

---

## Controls

Any controller supported by SDL3 works automatically (pre-tuned for **DualShock 4 / DualSense**, with the same positions on Xbox and Switch controllers). The keyboard remains active alongside the controller.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="art/controls-dark.png">
  <img alt="Modern controller layout overview" src="art/controls-light.png">
</picture>

### Gamepad (PlayStation / Xbox)

| Input | On Foot | Driving |
| --- | --- | --- |
| **Left Stick** | Run (360° instant turn) | Steer (`screen-relative` or `hood` in `F1`) |
| **Right Stick** | Aim 360° (laser sight) | Aim tank turret |
| **R2 / RT** | — | Progressive analog throttle |
| **L2 / LT** | Hold for smart lock-on | Smart brake, hold to reverse |
| **Square / X** | Fire / attack | Fire (tank cannon / drive-bys) |
| **Cross / A** | Jump / dodge-roll fire | Handbrake |
| **Triangle / Y** | Enter vehicle | Exit vehicle *(hold post-fail: Taxi Retry)* |
| **Circle / B** | Special (burp/fart) | Horn / siren |
| **L1 / LB** | Hold: 6-wedge Weapon Wheel (tap: prev weapon) | Previous weapon (drive-bys) |
| **R1 / RB** | Next weapon | Next weapon (drive-bys) |
| **L3** | — | Horn / siren (without `R3`) |
| **R3** | Tap: dismiss brief / open **1997 Belt Pager** · Hold: reset zoom | Tap: dismiss brief / open **1997 Belt Pager** · Hold: reset zoom |
| **D-Pad Up / Down** | Camera zoom in / out | Zoom in / out · Hold Down when damaged (`≥65%`): GPS to nearest Pay 'n' Spray |
| **D-Pad Left / Right** | — | Previous / next radio station (incl. Custom FM) |
| **Touchpad / Share (View)** | Tap: **City Map & GPS** · Hold Share: Quick-Save | Tap: **City Map & GPS** · Hold Share: Quick-Save |
| **Options / Menu** | Pause & Save menu · `Options + R1`: Quick-Save | Pause & Save menu · `Options + R1`: Quick-Save |
| **L3 + R3** or **PS / Guide** | Open **`F1` Settings & Cheats** | Open **`F1` Settings & Cheats** |

In the **City Map**: stick/D-pad pans, `D-Pad Up/Down` zooms, `Square`/`X` drops or clears a GPS waypoint, `Cross`/`R3` recenters, and `Circle`/`Touchpad`/`Share` closes. In name entry screens, `Triangle`/`Y` opens the on-screen keyboard.

### macOS Keyboard Shortcuts

| Key | Action |
| --- | --- |
| **`F1`** | Open settings & cheats overlay |
| **`F3`** | Cycle city lighting (`Day` / `Dusk` / `Night`) *(in GTA 2: `F2`/`F3` change radio)* |
| **`F4`** / **`Shift+F4`** | Cycle CRT / Scanline shader / toggle 3dfx Voodoo emulation |
| **`F5`** | Quick-Save |
| **`F6`** / **`Esc`** | Pause menu (Continue, Save, End level, Exit to Desktop) |
| **`F9`** | Dismiss active mission brief, or toggle the **1997 Belt Pager** |
| **`M`** | Toggle City Map (`Arrows` pan, `+/-` zoom, `W` GPS pin, `Space`/`R` recenter) |
| **`G`** | Set GPS route to nearest Pay 'n' Spray |
| **`R`** | Trigger Taxi Retry when the post-fail prompt is shown |
| **`Z`** / **`X`** | Previous / next weapon on foot (includes restored Firebomb) |
| **`+`** / **`-`** | Camera zoom in / out |
| **`Cmd+F`**, **`Option+Return`**, **`F11`** | Toggle fullscreen |
| **`Cmd+Q`** | Cleanly exit to macOS |
| **`F7`** / **`F8`** | Debug report snapshot (`F7`) / give all weapons & cycle car (`F8`) *(source builds)* |

---

## User Files, Mods, Custom Radio & Multiplayer

All writable data is kept outside your game install under **`~/.local/share/joyride/`**:

| Path | Purpose |
| --- | --- |
| `joyride.cfg` | Shared settings edited by `F1` |
| `saves/` (`saves-<profile>/`) | Chapter saves & mission-start autosaves |
| `overlay/` (`overlay-<profile>/`) | Original game registry/profile files (`PLAYER_A.DAT`, etc.) |
| `maps/` (`maps-<profile>/`) | Cached city map images generated from your game files |
| `mods/gta1/` (`mods/<profile>/`) | Drop-in file overrides & high-res PNG texture replacements (`F1 → Mods folder`) |
| `music/` | **Custom FM**: drop `.wav`, `.mp3`, `.ogg`, or `.flac` tracks here to add a custom in-game radio station |
| `debug/` | Diagnostic snapshots written by `F7` |

### Supported Game Data

The core game data is identical across the original 1997 CD, Steam, and the 2002 Rockstar Classics release (`GTAINSTALLER.exe`). See [`docs/sources.md`](docs/sources.md) for file-by-file details.

| Source | Recompiled Executable | Music |
| --- | --- | --- |
| Rockstar Classics (2002) / Steam | **`WINO/Grand Theft Auto.exe`** | `Music/Track1–10.wav` |
| Original CD (1997) | Data only (uses the 2002 executable target) | CD audio tracks 2–11 |
| GTA 2 (2004 Rockstar Classics / Steam) | **`gta2.exe`**, `d3ddll.dll`, `Dmavideo.dll` | `data/Audio` |

### Missing City Sounds? (Rockstar Classics / Steam GTA 1)

**What's the problem?** In GTA 1, when you're on foot the game plays a minute-long loop of city background noise (traffic, crowds, distant sirens). In the free **Rockstar Classics** and **Steam** versions, that recording was ripped wrong: `Music/Track9.wav` and `Music/Track10.wav` are both the *same* half-second police siren repeating over and over. Played straight, you hear an endless "nee-naw" every time you get out of a car. Fans have known about this for years (the "cop sounds instead of atmo" bug).

**What does joyride do about it?** joyride listens to the file when the game opens it. If it's the broken siren loop, joyride **mutes it** (as long as **F1 → Tame alarms** is On, the default). So by default you get *silence* on foot instead of a siren. That's better, but it isn't what the game is supposed to sound like.

**How do I get the real city sounds back?** You need the **original 1997 PC CD** of Grand Theft Auto (any BIN/CUE image of it works, e.g. `Grand Theft Auto (USA) (Rev 1).zip`). The correct recordings are on that disc as CD audio tracks 10 and 11. Run this once from the joyride folder:

```bash
python3 tools/restore-gta1-ambience.py "$HOME/Downloads/Grand Theft Auto (USA) (Rev 1).zip"
```

You can also hand it a `.cue` file, a folder containing the `.cue` and `.bin` files, or a folder of already-ripped tracks. If you're doing a fresh install, the quick-start script can do it for you: add `--gta1-cd "/path/to/the CD image.zip"`.

**Where do the files go?** Into joyride's mods folder: `~/.local/share/joyride/mods/gta1/Music/Track9.wav` (police scanner) and `Track10.wav` (street ambience). Your game install is **never modified**; the mods folder simply takes priority over it. To undo, delete those two files.

**When does it take effect?** The next time you start the game. Nothing else needs changing as long as **F1 → Mods folder** is On (the default). As a bonus, the radio's **Police Scanner** station plays the real scanner chatter instead of the siren.

**I don't have the CD. Am I missing anything important?** No. The game plays exactly the same; walking around is just quieter. All music stations, car sounds, gunfire and voices are unaffected.

### Network Play (Common)

Up to 4 players can connect via Joyride's built-in DirectPlay over TCP/UDP (**port `47624`**, configurable with `JOYRIDE_NET_PORT`).
- **Host:** *Gather Network* → choose character/city → *Internet TCP/IP Connection (joyride)* → start session.
- **Join:** LAN sessions are discovered automatically; over the internet, launch with `JOYRIDE_NET_HOST=<host address>` (host forwards TCP & UDP `47624`).
- Gameplay mods/cheats that alter simulation determinism automatically yield to vanilla rules online so clients stay in sync.

---

## Bug Reports, Feedback & Pull Requests

Because much of this fork beyond Liberty City Chapter 1 has not yet been fully playtested, **bug reports and PRs are hugely appreciated** — especially around:
- San Andreas & Vice City missions, saves, and retries
- *GTA: London 1969*, *GTA: London 1961*, and *GTA 2* on Apple Silicon
- Edge cases with `screen-relative` steering, roof cutaway, GPS routing, or Dusk/Night lighting
- Intel Macs, external displays, and AirPlay setups

When filing a bug report, pressing **`F7`** during play saves a snapshot to `~/.local/share/joyride/debug/<timestamp>/`. Attaching `report.txt` (along with your chapter/mission name and display/controller setup) is a huge help — please **do not attach `memory.bin`** to public issues.

---

## License

The source code in this repository is licensed under the [MIT License](LICENSE) (original work copyright © 2026 Alberto de Tena; macOS Metal & modernization fork additions copyright © 2026 Dennis Gutierrez). Original artwork in `art/` is CC0 from upstream Joyride.

This license covers **only the code in this repository** — not the original games, their executables or assets, nor any code generated locally from them (`gen/`), which remain the property of their respective rights holders.
