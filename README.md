# Enhanced Joyride for Mac — Apple Silicon (Metal) & Modernized Edition

A native **Apple Silicon (`arm64`) macOS** fork of [Txukie/joyride](https://github.com/Txukie/joyride): a static recompilation of *Grand Theft Auto* (1997), *GTA: London 1969*, *GTA: London 1961*, and *Grand Theft Auto 2* into portable C, rendered natively through **SDL3** and **Apple Metal (`SDL_GPU`)**, paired with a toggleable modernization suite inspired by *GTA: Chinatown Wars*.

> [!IMPORTANT]
> **Clean-Room Distribution — No Copyrighted Game Code or Assets Included.**
> You must supply your own copy of the game (Rockstar Classics 2002 freeware `GTAINSTALLER.exe`, Steam, or original disc data). The game executable is statically lifted to C and linked locally on your Mac — neither this repository nor the standalone `.app` release archive contains any lifted game code or Rockstar assets.

> [!WARNING]
> **Experimental / Work in Progress — Built with Gemini — Help Wanted!**
> * **AI-Assisted Development:** The macOS Metal shader pipeline, *Chinatown Wars*–inspired modernization systems, bug fixes, and standalone `.app` / Quiver packaging in this fork were built iteratively with **Google Gemini** (directed, playtested, and curated on Apple Silicon macOS by Dennis Gutierrez).
> * **Playtest Coverage:** *Grand Theft Auto* has been played through **Liberty City Chapters 1–2 and into early San Andreas** on Apple Silicon macOS with a DualShock 4 controller. Later chapters (San Andreas, Vice City), *GTA: London 1969*, *GTA: London 1961*, *GTA 2*, and network multiplayer remain **lightly tested or untested** — expect bugs and rough edges.
> * **Exploratory 3D Views Are Incomplete & Untested:** The **3dSen-style 3D Chase and First-Person Perspective modes (`V` / `F1 → Camera & HUD → 3D Perspective`)** are **strictly exploratory, incomplete, and largely untested prototypes** extruded from `.CMP` map blocks and 2D sprite billboards. Expect visual artifacts, clipping, missing polish, and rough camera/aiming behavior. **Classic Top-Down** (with optional 12°/18° Chinatown tilt) is the primary supported way to play.
>
> Bug reports, playtest notes, and pull requests are welcome!

---

## Attribution & Upstream

This project is a macOS-focused modernization fork of **[Txukie/joyride](https://github.com/Txukie/joyride)**, created by **Alberto de Tena** under the [MIT License](LICENSE), built on **[sp00nznet/pcrecomp](https://github.com/sp00nznet/pcrecomp)**'s x86-to-C static recompiler and `win32hle` layer.

All credit for the core binary lifting pipeline, DirectDraw / Miles Sound System / Smacker / DirectPlay HLE layer, frame interpolation foundation, save/retry framework, and launcher goes to Alberto de Tena and the `pcrecomp` contributors.

This repository documents **Apple Silicon macOS** builds and the features specific to this fork. For upstream documentation or other platforms, see [Txukie/joyride](https://github.com/Txukie/joyride).

---

## What This Fork Adds

Every modernization option below can be toggled live in the categorized 6-tab **`F1` (`L3+R3` / `PS` button)** settings menu so purists can revert any system back to 1997 rules at any time.

### Native Apple Silicon & Metal GPU Rendering
- **Native Metal `SDL_GPU` Pipeline (`src/platform/shaders_msl.h`):** Embedded Metal Shading Language (MSL) shaders tuned for Apple Silicon (`-mcpu=apple-m1`) with zero external shader compiler required.
- **Minimal Static LGPLv2.1+ FFmpeg:** Decode-only Smacker (`MOVIE.SMK`), MJPEG, and GTA 2 Bink support built statically with zero GPL (`x264`/`x265`) or Homebrew FFmpeg dylib chains.
- **Texture Upscaling & Filtering:** Live toggle between `xBR`, `Sharp-HD`, `bilinear`, and `sharp` (nearest).
- **Dynamic Day–Night Cycle & City Lighting (`F3`):** Static `Day`, `Dusk`, and `Night` presets plus an **`Auto (Dynamic Cycle)`** 24-hour loop (configurable duration, default 20 real-time minutes) that smoothly interpolates ambient lighting, palette tint, shadows, vehicle headlights, glowing brake lights, and flashing police sirens on Metal.
- **Stackable 3dfx Voodoo + CRT Pipeline (`F4` / `Shift+F4`):** Optional 16-bit RGB565 3dfx Glide RAMDAC emulation that stacks cleanly with `scanlines`, `Trinitron`, and curved `arcade CRT` shaders.
- **MacBook & TV Display Modes:** Streamlined full-screen scaling presets (`Auto Full Screen`, `1x`/`2x`/`3x` render scale, `MacBook 16:10`, `1080p TV 16:9`, `Classic 4:3`), live `FOV` zoom control, and an **AirPlay / TV mode** (locked `60 Hz` low-lag pacing with `4:2:0` chroma-safe CRT filtering).
- **3D Camera & Readability:** Chinatown Wars–style oblique camera tilt (`12°` / `18°` or classic vertical), velocity-decoupled look-ahead (eliminates steering wobble), asymmetric speed-scaled zoom-out, automatic GPU roof/wall cutaway when driving inside garages or under overpasses, map ambient occlusion, and underpass X-ray silhouettes.
- **Exploratory 3dSen-Style 3D Chase & First-Person Views (`V` — Prototype / Incomplete):** Experimental perspective renderer projecting the original `.CMP` voxel blocks and sprites into third-person chase or first-person views. **Untested, incomplete, and strictly exploratory** — toggle back to `Classic` anytime with `V`.

### Navigation, Waypoints, HUD & Diegetic 1997 Belt Pager
- **Corner Radar & Poster City Map (`Touchpad` / `Share` / `M`):** Live circular corner radar plus pan/zoom full-city map with custom GPS pins, district labels, and discovered Pay 'n' Spray / shop icons.
- **3D Elevation-Aware Road GPS:** Elevation-separated `(X, Y, Z)` road graph keeps bridges, overpasses, and underpasses distinct via real `.CMP` slope ramps and projects translucent turn chevrons directly onto street intersections.
- **Contextual Mission Waypoints & Garage Entry Aprons:** Target reticles inspect active `.MIS` triggers to display action tags (`[DRIVE IN]`, `[NEED CAR]`, `[WRONG VEHICLE]`, `[ON FOOT]`, `[PICK UP]`, `[STEAL CAR]`, `[KILL]`), pulsing ground-level garage entry aprons with alignment chevrons, and `▲ ABOVE` / `▼ BELOW` elevation badges.
- **1997 LCD Belt Pager (`R3` / `F9`):** Pinned active mission brief slot (never overwritten by ambient gag messages), scrollable session pager history (`[MISSION]` / `[PAGER TIP]`), Taxi Express / Trip Skip fast-travel, full manual radio tuner, and active timer cards showing why a timer started and what to do.
- **Non-Overlapping Retry Banner & HUD Queue:** Dedicated 10-second mission retry layer with a visual `Triangle` / `R` hold progress bar, FIFO HUD notification queue, chapter score/jobs counter, live vehicle damage gauge, oncoming train warnings, **Custom FM** user radio station, and tamed/shortened 1997 car alarms.

### Modern Controls, Driving, Combat & Mission Recovery
- **Modern Vehicle Handling (`F1 → Controls & Driving`):** Continuous proportional analog steering with speed sensitivity, damped wheel self-centering, optional `screen-relative` ("point-and-drive") or `hood` steering with road-grid assist, smart `L2` brake-then-reverse, arcade lateral grip (loose when handbraking), and collision spinout damping.
- **Twin-Stick Combat & Aim Assist:** 360° aiming with threat-priority smart lock-on, laser sight, Rocket Launcher blast-radius ring, 6-wedge radial weapon wheel (`L1`), and DualShock 4 rumble + wanted-level/health lightbar feedback.
- **Rebalanced Police Takedowns:** Speed-scaled collision damage multiplier against active cruisers, immobilized/smoking wreck takedowns, and on-foot pursuit officer takedown credit to actively knock heads off your wanted meter.
- **Saves, Retries, Pause-Menu Restart & Restored Cut Content:**
  - Persistent chapter saves, mid-mission sub-phone retry checkpoints, and a **Pause-Menu `Restart Mission`** option (`F6` / `Esc` / `Options`) with confirmation to cleanly reset soft-locked contracts without burning the payphone.
  - `2x` mission/event timers on short timed tasks (`< 3 min`), forgiving *Wasted*/*Busted* penalties, optional **5-heart health** with fire-extinguish roll, restored cut GTA 1 **Firebomb** weapon, restored **San Andreas trams**, breakable street poles/props, texture/data mod folder support, and live **`F1` cheat toggles** (disabled in network games).

---

## Installing & Running on macOS (Apple Silicon)

### Option A: Standalone `Enhanced Joyride.app` Release (No Homebrew Required)

The standalone clean-room macOS archive (`enhanced-joyride-macos-arm64-v*.zip`) bundles `Enhanced Joyride.app` (with static LGPL FFmpeg, SDL3, SDL3_ttf, libarchive, and a self-contained relocatable Python lifter) plus a `recomplauncher.json` manifest for **Quiver Launcher / RecompLauncher Easy Setup**.

1. **One-time prerequisite:** Make sure Apple Xcode Command Line Tools are installed so your Mac can link the locally lifted game code:
   ```bash
   xcode-select --install
   ```
2. **Easy Setup (Quiver Launcher / RecompLauncher)** *or* **One-Command Terminal Setup:**
   Unzip `enhanced-joyride-macos-arm64-v*.zip` and run:
   ```bash
   "Enhanced Joyride.app/Contents/MacOS/enhanced-joyride-setup" prepare \
     --source "/path/to/GTAINSTALLER.exe_or_Steam_GTA_folder"
   ```
   Optional expansion and ambience flags can be passed in the same command:
   ```bash
   "Enhanced Joyride.app/Contents/MacOS/enhanced-joyride-setup" prepare \
     --source "/path/to/GTAINSTALLER.exe" \
     --london1969 "/path/to/London1969.cue" \
     --london1961 "/path/to/GTAL1961.EXE" \
     --ambience "/path/to/GTA1_1997_CD.zip"
   ```
   This unpacks your game files into `~/Library/Application Support/EnhancedJoyride/`, verifies `WINO/Grand Theft Auto.exe`, lifts and links your local engine binary into `~/Library/Application Support/EnhancedJoyride/bin/enhanced-joyride-engine`, and ad-hoc signs it.
3. **Launch:** Double-click **`Enhanced Joyride.app`** (launches GTA 1 directly) or launch specific profiles from Terminal / a launcher:
   ```bash
   open -W "Enhanced Joyride.app"
   "Enhanced Joyride.app/Contents/MacOS/enhanced-joyride" --game london1969
   "Enhanced Joyride.app/Contents/MacOS/enhanced-joyride" --game london1961 --fullscreen
   ```

---

### Option B: Building from Source on macOS (Apple Silicon)

#### Quick Start (Automated Script)

Clone with submodules and run the automated setup, static LGPL FFmpeg build, game unpacker, lifter, and Metal build script:

```bash
git clone --recursive https://github.com/iNdioNicarao/enhanced-joyride.git
cd enhanced-joyride
./tools/macos-quickstart.sh --gta1 "/path/to/GTAINSTALLER.exe"
```

Optional flags `--london1969`, `--london1961`, `--gta2`, `--gta1-cd`, and `--skip-brew` are supported (`./tools/macos-quickstart.sh --help`).

#### Manual Source Build

1. **Prerequisites:** Install Xcode Command Line Tools (`xcode-select --install`) and Homebrew build dependencies:
   ```bash
   brew install cmake ninja pkgconf sdl3 sdl3_ttf libarchive
   # Optional — only needed if you want the Qt Quick GUI launcher:
   brew install qt
   ```
2. **Build minimal static LGPLv2.1+ FFmpeg & Python lifting venv:**
   ```bash
   ./tools/build-ffmpeg-macos.sh
   python3 -m venv .venv
   .venv/bin/pip install -r tools/requirements.txt
   ```
3. **Build `enhanced-joyride-setup` and install your game files** (into `~/Library/Application Support/EnhancedJoyride/games/`):
   ```bash
   cmake -S launcher -B build-launcher -G Ninja \
     -DCMAKE_PREFIX_PATH="/opt/homebrew/opt/libarchive;/opt/homebrew"
   cmake --build build-launcher

   ./build-launcher/enhanced-joyride-setup prepare \
     --source "/path/to/GTAINSTALLER.exe_or_Steam_GTA_folder"
   # Optional GTA 2:
   ./build-launcher/enhanced-joyride-setup install gta2 "/path/to/GTA2_folder"
   ```
4. **Lift & compile:**
   ```bash
   # Grand Theft Auto (also runs London 1969 & London 1961):
   ./tools/lift.sh "$HOME/Library/Application Support/EnhancedJoyride/games/gta1/install/WINO/Grand Theft Auto.exe"
   cmake -S . -B build -G Ninja
   cmake --build build -j8

   ./build/enhanced-joyride --game gta1
   ./build/enhanced-joyride --game london1969
   ./build/enhanced-joyride --game london1961

   # Grand Theft Auto 2 (optional, separate build):
   .venv/bin/python tools/lift.py "$HOME/Library/Application Support/EnhancedJoyride/games/gta2/install/gta2.exe"
   cmake -S . -B build-gta2 -G Ninja -DJOYRIDE_GEN_DIR="$PWD/gen/gta2/recomp"
   cmake --build build-gta2 -j8
   ./build-gta2/enhanced-joyride --game gta2
   ```

#### Building Standalone `.app` Release Archives Locally

```bash
# Clean-room distributable archive (0 lifted game code, embeds relocatable Python + static LGPL FFmpeg):
./tools/macos-package.sh --clean-room

# Pre-linked local dev bundle (for personal testing only — do NOT redistribute):
./tools/macos-package.sh --prelinked
```

---

## CLI Options & Environment Variables

`enhanced-joyride` supports direct launch flags (and strips macOS LaunchServices `-psn_*` args automatically):

| Flag | Description |
| --- | --- |
| `--game <gta1\|london1969\|london1961\|gta2>` | Select game profile and auto-resolve its prepared game folder |
| `--data-dir <path>` | Override the data directory (also `JOYRIDE_DATA_DIR`) |
| `--config <path>` | Override `enhanced-joyride.cfg` path (also `JOYRIDE_CONFIG`) |
| `--fullscreen` / `--windowed` | Override fullscreen mode for this run (also `JOYRIDE_FULLSCREEN=0\|1`) |
| `--no-intro` | Skip the intro movie (also `JOYRIDE_NO_INTRO=1`) |
| `--strict` | Enable strict guest boot checks |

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
| **Triangle / Y** | Enter vehicle | Exit vehicle *(hold ~0.8s post-fail: Taxi Retry)* |
| **Circle / B** | Special (burp/fart) | Horn / siren |
| **L1 / LB** | Hold: 6-wedge Weapon Wheel (tap: prev weapon) | Previous weapon (drive-bys) |
| **R1 / RB** | Next weapon | Next weapon (drive-bys) |
| **L3** | — | Horn / siren (without `R3`) |
| **R3** | Tap: dismiss brief / open **1997 Belt Pager** · Hold: reset zoom | Tap: dismiss brief / open **1997 Belt Pager** · Hold: reset zoom |
| **D-Pad Up / Down** | Camera zoom in / out | Zoom in / out · Hold Down when damaged (`≥65%`): GPS to nearest Pay 'n' Spray |
| **D-Pad Left / Right** | — | Previous / next radio station (incl. Custom FM) |
| **Touchpad / Share (View)** | Tap: **City Map & GPS** · Hold Share: Quick-Save | Tap: **City Map & GPS** · Hold Share: Quick-Save |
| **Options / Menu** | Pause, Save & Restart Mission menu · `Options + R1`: Quick-Save | Pause, Save & Restart Mission menu · `Options + R1`: Quick-Save |
| **L3 + R3** or **PS / Guide** | Open **`F1` Settings & Cheats** | Open **`F1` Settings & Cheats** |

In the **City Map**: stick/D-pad pans, `D-Pad Up/Down` zooms, `Square`/`X` drops or clears a GPS waypoint, `Cross`/`R3` recenters, and `Circle`/`Touchpad`/`Share` closes. In name entry screens, `Triangle`/`Y` opens the on-screen keyboard.

### macOS Keyboard Shortcuts

| Key | Action |
| --- | --- |
| **`F1`** | Open categorized 6-tab Settings & Cheats overlay |
| **`F3`** | Cycle city lighting (`Day` / `Dusk` / `Night` / `Auto`) *(in GTA 2: `F2`/`F3` change radio)* |
| **`F4`** / **`Shift+F4`** | Cycle CRT / Scanline shader / toggle 3dfx Voodoo emulation |
| **`F5`** | Quick-Save |
| **`F6`** / **`Esc`** | Pause menu (Continue, Save, Restart Mission, Pager History, End level, Exit to Desktop) |
| **`F9`** | Dismiss active mission brief, or toggle the **1997 Belt Pager** |
| **`M`** | Toggle City Map (`Arrows` pan, `+/-` zoom, `W` GPS pin, `Space`/`R` recenter) |
| **`G`** | Set GPS route to nearest Pay 'n' Spray |
| **`R`** | Hold to trigger Taxi Retry when the post-fail prompt is shown |
| **`V`** | Toggle **exploratory / incomplete** 3D Perspective (`Classic` / `3rd-Person Chase` / `1st-Person`) |
| **`Z`** / **`X`** | Previous / next weapon on foot (includes restored Firebomb) |
| **`+`** / **`-`** | Camera zoom in / out |
| **`Cmd+F`**, **`Option+Return`**, **`F11`** | Toggle fullscreen |
| **`Cmd+Q`** | Cleanly exit to macOS |
| **`F7`** / **`F8`** | Debug report snapshot (`F7`) / give all weapons & cycle car (`F8`) *(non-release source builds)* |

---

## User Files, Mods, Custom Radio & Multiplayer

Enhanced Joyride for Mac stores all writable data isolated from upstream `joyride` under **`~/Library/Application Support/EnhancedJoyride/`** (overrideable with `--data-dir` or `JOYRIDE_DATA_DIR`):

| Path | Purpose |
| --- | --- |
| `enhanced-joyride.cfg` | Shared settings edited by `F1` (overrideable with `--config` / `JOYRIDE_CONFIG`) |
| `games/` | Unpacked/assembled `gta1`, `london1969`, `london1961`, and `gta2` game folders |
| `bin/` | Locally linked clean-room engine binary (`enhanced-joyride-engine`) when using the `.app` release |
| `saves/` (`saves-<profile>/`) | Chapter saves & mission-start autosaves |
| `overlay/` (`overlay-<profile>/`) | Original game registry/profile files (`PLAYER_A.DAT`, `REPLAY.REP`, etc.) |
| `maps/` (`maps-<profile>/`) | Cached city poster map images generated from your game files |
| `mods/gta1/` (`mods/<profile>/`) | Drop-in file overrides & high-res PNG texture replacements (`F1 → Mods folder`) |
| `music/` | **Custom FM**: drop `.wav`, `.mp3`, `.ogg`, or `.flac` tracks here to add a custom in-game radio station |
| `debug/` | Diagnostic snapshots written by `F7` (source builds) |

### Supported Game Data

The core game data is identical across the original 1997 CD, Steam, and the 2002 Rockstar Classics release (`GTAINSTALLER.exe`). See [`docs/sources.md`](docs/sources.md) for file-by-file details.

| Source | Recompiled Executable | Music |
| --- | --- | --- |
| Rockstar Classics (2002) / Steam | **`WINO/Grand Theft Auto.exe`** | `Music/Track1–10.wav` |
| Original CD (1997) | Data only (uses the 2002 executable target) | CD audio tracks 2–11 |
| GTA 2 (2004 Rockstar Classics / Steam) | **`gta2.exe`**, `d3ddll.dll`, `Dmavideo.dll` | `data/Audio` |

### Missing City Sounds? (Rockstar Classics / Steam GTA 1)

**What's the problem?** In GTA 1, when you're on foot the game plays a minute-long loop of city background noise (traffic, crowds, distant sirens). In the free **Rockstar Classics** and **Steam** versions, that recording was ripped wrong: `Music/Track9.wav` and `Music/Track10.wav` are both the *same* half-second police siren repeating over and over. Played straight, you hear an endless "nee-naw" every time you get out of a car. Fans have known about this for years (the "cop sounds instead of atmo" bug).

**What does Enhanced Joyride do about it?** The engine listens to the file when the game opens it. If it's the broken siren loop, Enhanced Joyride **mutes it** (as long as **F1 → Audio → Tame alarms** is On, the default). So by default you get *silence* on foot instead of a siren.

**How do I get the real city sounds back?** You need the **original 1997 PC CD** of Grand Theft Auto (any BIN/CUE image of it works, e.g. `Grand Theft Auto (USA) (Rev 1).zip`). The correct recordings are on that disc as CD audio tracks 10 and 11. Pass `--ambience` to `enhanced-joyride-setup prepare`, pass `--gta1-cd` to `tools/macos-quickstart.sh`, or run once from the repo folder:

```bash
python3 tools/restore-gta1-ambience.py "$HOME/Downloads/Grand Theft Auto (USA) (Rev 1).zip"
```

**Where do the files go?** Into `~/Library/Application Support/EnhancedJoyride/mods/gta1/Music/Track9.wav` (police scanner) and `Track10.wav` (street ambience). Your game install is **never modified**; to undo, delete those two files.

**I don't have the CD. Am I missing anything important?** No. The game plays identically; walking around is just quieter. All music stations, car sounds, gunfire, and voices are unaffected.

### Network Play (Common)

Up to 4 players can connect via DirectPlay over TCP/UDP (**port `47624`**, configurable with `JOYRIDE_NET_PORT`).
- **Host:** *Gather Network* → choose character/city → *Internet TCP/IP Connection (joyride)* → start session.
- **Join:** LAN sessions are discovered automatically; over the internet, launch with `JOYRIDE_NET_HOST=<host address>` (host forwards TCP & UDP `47624`).
- Gameplay mods/cheats that alter simulation determinism automatically yield to vanilla rules online so clients stay in sync.

---

## Bug Reports, Feedback & Pull Requests

Because much of this fork beyond Liberty City Chapters 1–2 and early San Andreas has not yet been fully playtested, **bug reports and PRs are hugely appreciated** — especially around:
- San Andreas & Vice City missions, saves, retries, and Restart Mission edge cases
- *GTA: London 1969*, *GTA: London 1961*, and *GTA 2* on Apple Silicon
- 3D GPS overpass routing, contextual waypoint tags, Day–Night cycle visuals, and police takedowns
- The exploratory/incomplete **3dSen-style 3D views** (`V` key)
- External displays, TV scaling, and AirPlay setups

When filing a bug report from a source build, pressing **`F7`** during play saves a snapshot to `~/Library/Application Support/EnhancedJoyride/debug/<timestamp>/`. Attaching `report.txt` (along with your chapter/mission name and display/controller setup) is a huge help — please **do not attach `memory.bin`** to public issues.

---

## License

The source code in this repository is licensed under the [MIT License](LICENSE) (original work copyright © 2026 Alberto de Tena; macOS Metal & modernization fork additions copyright © 2026 Dennis Gutierrez). Original artwork in `art/` is CC0 from upstream Joyride.

This license covers **only the code in this repository** — not the original games, their executables or assets, nor any code generated locally from them (`gen/`), which remain the property of their respective rights holders.
