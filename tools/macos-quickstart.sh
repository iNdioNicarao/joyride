#!/usr/bin/env bash
# Turnkey Apple Silicon macOS setup, game unpacker, static LGPL FFmpeg builder,
# static lifter, and Metal/SDL3 builder for Enhanced Joyride for Mac.
#
# Contains ZERO copyrighted game code or assets: it unpacks, lifts, and
# compiles your own copy of Grand Theft Auto (1997), London 1969/1961,
# and/or GTA 2 locally on your Mac.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: ./tools/macos-quickstart.sh [options]

Automates Homebrew dependencies, minimal static LGPLv2.1+ FFmpeg, Python
lifting environment, enhanced-joyride-setup, game file installation, static
recompilation (lifting), and native macOS Metal/SDL3 compilation.

Options:
  --gta1 <path>         Path to GTAINSTALLER.exe or an existing GTA 1 install
                        folder containing WINO/ and GTADATA/
  --london1969 <path>   Path to GTA: London 1969 .cue/.iso/mounted disc
                        (requires GTA 1 installed first)
  --london1961 <path>   Path to GTAL1961.EXE (requires London 1969)
  --gta2 <path>         Path to a GTA 2 install folder containing gta2.exe
  --gta1-cd <path>      Optional: your ORIGINAL 1997 GTA 1 CD image (.zip of the
                        BIN/CUE, a .cue, or a folder of its tracks). Restores the
                        on-foot city sounds that the Rockstar Classics version
                        ships broken (see README: "Missing City Sounds?")
  --skip-brew           Skip checking/installing Homebrew dependencies
  -h, --help            Show this help message

Examples:
  # Install GTA 1 from Rockstar Classics installer, lift, and compile:
  ./tools/macos-quickstart.sh --gta1 "$HOME/Downloads/GTAINSTALLER.exe"

  # Install GTA 1 + London 1969 + London 1961 in one run:
  ./tools/macos-quickstart.sh \
    --gta1 "$HOME/Downloads/GTAINSTALLER.exe" \
    --london1969 "$HOME/Downloads/London1969.cue" \
    --london1961 "$HOME/Downloads/GTAL1961.EXE"

  # Prepare tools only (or re-lift/rebuild already-installed games):
  ./tools/macos-quickstart.sh
EOF
}

GTA1_SRC=""
LONDON1969_SRC=""
LONDON1961_SRC=""
GTA2_SRC=""
GTA1_CD_SRC=""
SKIP_BREW=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --gta1)
            [[ $# -ge 2 ]] || { echo "Error: --gta1 requires a path" >&2; exit 1; }
            GTA1_SRC="$2"
            shift 2
            ;;
        --london1969)
            [[ $# -ge 2 ]] || { echo "Error: --london1969 requires a path" >&2; exit 1; }
            LONDON1969_SRC="$2"
            shift 2
            ;;
        --london1961)
            [[ $# -ge 2 ]] || { echo "Error: --london1961 requires a path" >&2; exit 1; }
            LONDON1961_SRC="$2"
            shift 2
            ;;
        --gta2)
            [[ $# -ge 2 ]] || { echo "Error: --gta2 requires a path" >&2; exit 1; }
            GTA2_SRC="$2"
            shift 2
            ;;
        --gta1-cd)
            [[ $# -ge 2 ]] || { echo "Error: --gta1-cd requires a path" >&2; exit 1; }
            GTA1_CD_SRC="$2"
            shift 2
            ;;
        --skip-brew)
            SKIP_BREW=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            echo "Run '$0 --help' for usage." >&2
            exit 1
            ;;
    esac
done

# 1. Verify macOS and Xcode Command Line Tools
if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "Error: macos-quickstart.sh is intended for macOS (Darwin)." >&2
    exit 1
fi

ARCH="$(uname -m)"
echo "==> Detected macOS ($ARCH)"
if [[ "$ARCH" != "arm64" ]]; then
    echo "Warning: This fork is tuned for Apple Silicon (arm64); Intel macOS is untested." >&2
fi

if ! xcode-select -p >/dev/null 2>&1; then
    echo "Error: Xcode Command Line Tools are not installed." >&2
    echo "Install them with: xcode-select --install" >&2
    exit 1
fi

# Locate source tree root (supports running as ./tools/macos-quickstart.sh or from repo root)
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [[ -f "$SCRIPT_DIR/../CMakeLists.txt" ]]; then
    ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
elif [[ -f "$PWD/CMakeLists.txt" ]]; then
    ROOT="$PWD"
else
    echo "Error: Run this script from inside an Enhanced Joyride source checkout or extracted source-full tarball." >&2
    echo "Example:" >&2
    echo "  git clone --recursive https://github.com/iNdioNicarao/enhanced-joyride.git" >&2
    echo "  cd enhanced-joyride && ./tools/macos-quickstart.sh --gta1 \"/path/to/GTAINSTALLER.exe\"" >&2
    exit 1
fi

cd "$ROOT"

# Resolve macOS data directory using the same precedence as src/host/main.c and games.cpp
if [[ -n "${JOYRIDE_DATA_DIR:-}" ]]; then
    DATA_DIR="$JOYRIDE_DATA_DIR"
elif [[ -n "${XDG_DATA_HOME:-}" ]]; then
    DATA_DIR="$XDG_DATA_HOME/enhanced-joyride"
else
    DATA_DIR="$HOME/Library/Application Support/EnhancedJoyride"
fi

# 2. Ensure external/pcrecomp submodule is populated
if [[ ! -f "$ROOT/external/pcrecomp/runtime/win32hle/win32hle.h" ]]; then
    if [[ -d "$ROOT/.git" ]] || [[ -f "$ROOT/.git" ]]; then
        echo "==> Initializing external/pcrecomp git submodule..."
        git submodule update --init --recursive
    fi
fi

if [[ ! -f "$ROOT/external/pcrecomp/runtime/win32hle/win32hle.h" ]]; then
    echo "Error: external/pcrecomp is missing!" >&2
    echo "GitHub's default auto-generated Source code archive omits git submodules." >&2
    echo "Please either:" >&2
    echo "  1) Clone with submodules: git clone --recursive https://github.com/iNdioNicarao/enhanced-joyride.git" >&2
    echo "  2) Download the release archive from the GitHub Releases page." >&2
    exit 1
fi

# 3. Check/install Homebrew dependencies (FFmpeg is built statically as LGPLv2.1+ below)
BREW_BIN=""
if command -v brew >/dev/null 2>&1; then
    BREW_BIN="$(command -v brew)"
elif [[ -x /opt/homebrew/bin/brew ]]; then
    BREW_BIN="/opt/homebrew/bin/brew"
elif [[ -x /usr/local/bin/brew ]]; then
    BREW_BIN="/usr/local/bin/brew"
fi

if [[ -n "$BREW_BIN" ]]; then
    eval "$("$BREW_BIN" shellenv)"
    BREW_PREFIX="$("$BREW_BIN" --prefix)"
else
    if [[ "$ARCH" == "arm64" ]]; then
        BREW_PREFIX="/opt/homebrew"
    else
        BREW_PREFIX="/usr/local"
    fi
fi

if [[ "$SKIP_BREW" -eq 0 ]]; then
    if [[ -z "$BREW_BIN" ]]; then
        echo "Error: Homebrew not found. Install Homebrew from https://brew.sh or re-run with --skip-brew." >&2
        exit 1
    fi
    REQUIRED_FORMULAE=(cmake ninja pkgconf sdl3 sdl3_ttf libarchive)
    MISSING_FORMULAE=()
    for pkg in "${REQUIRED_FORMULAE[@]}"; do
        if ! "$BREW_BIN" list --formula "$pkg" >/dev/null 2>&1; then
            MISSING_FORMULAE+=("$pkg")
        fi
    done
    if [[ ${#MISSING_FORMULAE[@]} -gt 0 ]]; then
        echo "==> Installing missing Homebrew packages: ${MISSING_FORMULAE[*]}"
        "$BREW_BIN" install "${MISSING_FORMULAE[@]}"
    else
        echo "==> All required Homebrew packages are already installed."
    fi
else
    echo "==> Skipping Homebrew dependency check (--skip-brew)."
fi

# 3b. Build minimal static LGPLv2.1+ FFmpeg (Smacker/Bink/MJPEG decode-only, zero GPL deps)
echo "==> Ensuring minimal static LGPLv2.1+ FFmpeg..."
"$ROOT/tools/build-ffmpeg-macos.sh"
FFMPEG_STATIC_ROOT="$ROOT/build-deps/ffmpeg-macos-arm64"

# 4. Set up Python virtual environment for static lifting
if [[ ! -x "$ROOT/.venv/bin/python" ]]; then
    echo "==> Creating Python virtual environment (.venv)..."
    python3 -m venv "$ROOT/.venv"
fi
echo "==> Installing Python lifting requirements..."
"$ROOT/.venv/bin/pip" install --upgrade pip
"$ROOT/.venv/bin/pip" install -r "$ROOT/tools/requirements.txt"

# 5. Build enhanced-joyride-setup (and GUI enhanced-joyride-launcher if Qt 6 is installed)
echo "==> Building enhanced-joyride-setup..."
cmake -S "$ROOT/launcher" -B "$ROOT/build-launcher" -G Ninja \
    -DCMAKE_PREFIX_PATH="${BREW_PREFIX}/opt/libarchive;${BREW_PREFIX}"
cmake --build "$ROOT/build-launcher"

SETUP_BIN="$ROOT/build-launcher/enhanced-joyride-setup"

# 6. Install any user-supplied game archives/folders
if [[ -n "$GTA1_SRC" ]]; then
    echo "==> Installing Grand Theft Auto from: $GTA1_SRC"
    "$SETUP_BIN" install gta1 "$GTA1_SRC"
fi
if [[ -n "$LONDON1969_SRC" ]]; then
    echo "==> Installing GTA: London 1969 from: $LONDON1969_SRC"
    "$SETUP_BIN" install london1969 "$LONDON1969_SRC"
fi
if [[ -n "$LONDON1961_SRC" ]]; then
    echo "==> Installing GTA: London 1961 from: $LONDON1961_SRC"
    "$SETUP_BIN" install london1961 "$LONDON1961_SRC"
fi
if [[ -n "$GTA2_SRC" ]]; then
    echo "==> Installing Grand Theft Auto 2 from: $GTA2_SRC"
    "$SETUP_BIN" install gta2 "$GTA2_SRC"
fi

# 6b. Optional: restore GTA 1's on-foot city sounds from an original CD image
if [[ -n "$GTA1_CD_SRC" ]]; then
    echo "==> Restoring GTA 1 street ambience from your original CD: $GTA1_CD_SRC"
    python3 "$ROOT/tools/restore-gta1-ambience.py" --data-dir "$DATA_DIR" "$GTA1_CD_SRC" || \
        echo "Warning: could not restore the city sounds (the game still works; on foot it is just quiet)." >&2
fi

JOBS="$(sysctl -n hw.logicalcpu 2>/dev/null || echo 8)"
BUILT_ANY=0

# Helper to resolve a game folder from install/ or location file
resolve_game_dir() {
    local id="$1"
    local base="$DATA_DIR/games/$id"
    if [[ -d "$base/install" ]]; then
        echo "$base/install"
    elif [[ -f "$base/location" ]]; then
        tr -d '\r\n' < "$base/location"
    elif [[ -d "$base" ]]; then
        echo "$base"
    fi
}

# 7. Lift & compile Grand Theft Auto (also runs London 1969 & London 1961)
GTA1_DIR="$(resolve_game_dir gta1)"
GTA1_EXE="${GTA1_DIR:+${GTA1_DIR}/WINO/Grand Theft Auto.exe}"
if [[ -n "$GTA1_EXE" && -f "$GTA1_EXE" ]]; then
    echo "==> Lifting Grand Theft Auto.exe..."
    "$ROOT/tools/lift.sh" "$GTA1_EXE"
    echo "==> Building native Metal/SDL3 binary (build/enhanced-joyride)..."
    cmake -S "$ROOT" -B "$ROOT/build" -G Ninja \
        -DJOYRIDE_FFMPEG_STATIC_ROOT="$FFMPEG_STATIC_ROOT"
    cmake --build "$ROOT/build" -j"$JOBS"
    BUILT_ANY=1
fi

# 8. Lift & compile Grand Theft Auto 2 if present
GTA2_DIR="$(resolve_game_dir gta2)"
GTA2_EXE="${GTA2_DIR:+${GTA2_DIR}/gta2.exe}"
if [[ -n "$GTA2_SRC" ]] || [[ -n "$GTA2_EXE" && -f "$GTA2_EXE" ]]; then
    if [[ -n "$GTA2_EXE" && -f "$GTA2_EXE" ]]; then
        echo "==> Lifting gta2.exe..."
        "$ROOT/.venv/bin/python" "$ROOT/tools/lift.py" "$GTA2_EXE"
        echo "==> Building GTA 2 binary (build-gta2/enhanced-joyride)..."
        cmake -S "$ROOT" -B "$ROOT/build-gta2" -G Ninja \
            -DJOYRIDE_GEN_DIR="$ROOT/gen/gta2/recomp" \
            -DJOYRIDE_FFMPEG_STATIC_ROOT="$FFMPEG_STATIC_ROOT"
        cmake --build "$ROOT/build-gta2" -j"$JOBS"
        BUILT_ANY=1
    else
        echo "Warning: --gta2 was specified, but gta2.exe was not found under $DATA_DIR/games/gta2." >&2
    fi
fi

# 9. Summary & launch commands
echo ""
echo "========================================================================"
if [[ "$BUILT_ANY" -eq 1 ]]; then
    echo "Enhanced Joyride for Mac (Apple Silicon / Metal) build complete!"
    echo "Data directory: $DATA_DIR"
    echo ""
    if [[ -x "$ROOT/build/enhanced-joyride" ]]; then
        echo "Run Grand Theft Auto:"
        echo "  ./build/enhanced-joyride --game gta1"
        if [[ -d "$DATA_DIR/games/london1969/play" ]]; then
            echo ""
            echo "Run GTA: London 1969:"
            echo "  ./build/enhanced-joyride --game london1969"
        fi
        if [[ -d "$DATA_DIR/games/london1961/play" ]]; then
            echo ""
            echo "Run GTA: London 1961:"
            echo "  ./build/enhanced-joyride --game london1961"
        fi
    fi
    if [[ -x "$ROOT/build-gta2/enhanced-joyride" ]]; then
        echo ""
        echo "Run Grand Theft Auto 2:"
        echo "  ./build-gta2/enhanced-joyride --game gta2"
    fi
    echo ""
    echo "In-game: press F1 (or L3+R3 / PS button) for settings & cheats, F6/Esc for Pause & Save."
    AMB="$DATA_DIR/mods/gta1/Music/Track10.wav"
    if [[ -x "$ROOT/build/enhanced-joyride" && ! -f "$AMB" ]]; then
        echo ""
        echo "Tip: the Rockstar Classics GTA 1 is missing its on-foot city sounds (it ships a"
        echo "looping siren instead, which Enhanced Joyride mutes). If you own the original 1997 CD, run:"
        echo "  python3 tools/restore-gta1-ambience.py \"/path/to/your GTA CD image.zip\""
        echo "Details: README.md, section \"Missing City Sounds?\""
    fi
else
    echo "Toolchain and enhanced-joyride-setup are ready, but no game files are installed yet."
    echo ""
    echo "Next step — point the script at your own copy of GTA 1:"
    echo "  ./tools/macos-quickstart.sh --gta1 \"/path/to/GTAINSTALLER.exe\""
    echo ""
    echo "Or run './tools/macos-quickstart.sh --help' to see London 1969/1961 & GTA 2 options."
fi
echo "========================================================================"
