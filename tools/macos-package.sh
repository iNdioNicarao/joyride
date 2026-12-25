#!/usr/bin/env bash
# Enhanced Joyride for Mac — Dual-Mode Standalone macOS .app Packager.
#
#   tools/macos-package.sh [--clean-room | --prelinked]
#                          [--work-dir <dir>] [--out-dir <dir>] [--skip-manifest]
#
# Modes:
#   --clean-room (default): Builds JOYRIDE_RUNTIME_ONLY=ON + JOYRIDE_RELEASE=ON
#       (asserting zero lifted sub_* symbols in libjoyride_runtime.a / libwin32hle.a),
#       bundles mac_stub, enhanced-joyride-setup, static LGPL FFmpeg .a archives,
#       lifter scripts, and a relocatable arm64 Python environment.
#   --prelinked: Builds the full pre-linked enhanced-joyride binary (for local
#       testing/private builds; no bundled Python or .a runtime archives).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MODE="clean-room"
WORK_DIR=""
OUT_DIR="${ROOT}/dist"
SKIP_MANIFEST=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean-room) MODE="clean-room"; shift ;;
        --prelinked) MODE="prelinked"; shift ;;
        --work-dir) WORK_DIR="$2"; shift 2 ;;
        --work-dir=*) WORK_DIR="${1#*=}"; shift ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --out-dir=*) OUT_DIR="${1#*=}"; shift ;;
        --skip-manifest) SKIP_MANIFEST=1; shift ;;
        -h|--help)
            echo "usage: $0 [--clean-room | --prelinked] [--work-dir <dir>] [--out-dir <dir>] [--skip-manifest]"
            exit 0
            ;;
        *)
            echo "[package] ERROR: unknown option '$1'" >&2
            exit 64
            ;;
    esac
done

VERSION="$(sed -n 's/.*project(joyride_launcher VERSION \([0-9.]*\).*/\1/p' "$ROOT/launcher/CMakeLists.txt")"
VERSION="${VERSION:-2.0}"
WORK="${WORK_DIR:-$ROOT/build-macos-pkg/$MODE}"
STAGE="$WORK/stage"
APP="$STAGE/Enhanced Joyride.app"
FFMPEG_ROOT="$ROOT/build-deps/ffmpeg-macos-arm64"
MANIFEST_SRC="$ROOT/packaging/quiver/recomplauncher.json"

if [[ "$SKIP_MANIFEST" -eq 0 && ! -f "$MANIFEST_SRC" ]]; then
    echo "[package] ERROR: missing $MANIFEST_SRC (pass --skip-manifest to bypass)" >&2
    exit 1
fi

echo "== [1/6] Ensuring static LGPLv2.1+ FFmpeg ($FFMPEG_ROOT)"
"$ROOT/tools/build-ffmpeg-macos.sh"

mkdir -p "$WORK" "$OUT_DIR"

echo "== [2/6] Building Enhanced Joyride binaries ($MODE mode)"
cmake -S "$ROOT/launcher" -B "$WORK/build-setup" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DJOYRIDE_LAUNCHER_GUI=OFF \
    -DJOYRIDE_LAUNCHER_CLI=ON \
    -DCMAKE_PREFIX_PATH="/opt/homebrew/opt/libarchive;/opt/homebrew" >/dev/null
cmake --build "$WORK/build-setup" --target joyride-setup

if [[ "$MODE" == "clean-room" ]]; then
    cmake -S "$ROOT" -B "$WORK/build-rt" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DJOYRIDE_RUNTIME_ONLY=ON \
        -DJOYRIDE_RELEASE=ON \
        -DJOYRIDE_FFMPEG_STATIC_ROOT="$FFMPEG_ROOT" >/dev/null
    cmake --build "$WORK/build-rt" --target joyride_runtime win32hle enhanced-joyride-stub

    echo "== Checking clean-room legal symbol gate (nm -g)"
    if nm -g "$WORK/build-rt/libjoyride_runtime.a" "$WORK/build-rt/libwin32hle.a" 2>/dev/null \
       | grep -qE ' _?sub_[0-9A-Fa-f]{6,8}$'; then
        echo "[package] FATAL: lifted guest symbol (sub_*) found in clean-room runtime archives!" >&2
        exit 1
    fi
    echo "[package] Clean-room symbol gate PASSED (0 lifted sub_* symbols)."
else
    cmake -S "$ROOT" -B "$WORK/build-prelinked" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DJOYRIDE_RUNTIME_ONLY=OFF \
        -DJOYRIDE_RELEASE=ON \
        -DJOYRIDE_FFMPEG_STATIC_ROOT="$FFMPEG_ROOT" >/dev/null
    cmake --build "$WORK/build-prelinked" --target joyride
fi

echo "== [3/6] Assembling Enhanced Joyride.app skeleton, Info.plist, and app.icns"
rm -rf "$STAGE"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks" "$APP/Contents/Resources"

sed "s/@JOYRIDE_VERSION@/${VERSION}/g" "$ROOT/packaging/macos/Info.plist.in" > "$APP/Contents/Info.plist"
printf 'APPL????' > "$APP/Contents/PkgInfo"

# Generate Retina app.icns cleanly from tracked art/ PNG assets
ICONSET="$WORK/app.iconset"
rm -rf "$ICONSET"
mkdir -p "$ICONSET"
cp "$ROOT/art/joyride-16.png"  "$ICONSET/icon_16x16.png"
cp "$ROOT/art/joyride-32.png"  "$ICONSET/icon_16x16@2x.png"
cp "$ROOT/art/joyride-32.png"  "$ICONSET/icon_32x32.png"
cp "$ROOT/art/joyride-64.png"  "$ICONSET/icon_32x32@2x.png"
cp "$ROOT/art/joyride-128.png" "$ICONSET/icon_128x128.png"
cp "$ROOT/art/joyride-256.png" "$ICONSET/icon_128x128@2x.png"
cp "$ROOT/art/joyride-256.png" "$ICONSET/icon_256x256.png"
cp "$ROOT/art/joyride-512.png" "$ICONSET/icon_256x256@2x.png"
cp "$ROOT/art/joyride-512.png" "$ICONSET/icon_512x512.png"
sips -z 1024 1024 "$ROOT/art/joyride-512.png" --out "$ICONSET/icon_512x512@2x.png" >/dev/null
iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/app.icns"

install -m 755 "$WORK/build-setup/enhanced-joyride-setup" "$APP/Contents/MacOS/enhanced-joyride-setup"
if [[ "$MODE" == "clean-room" ]]; then
    install -m 755 "$WORK/build-rt/enhanced-joyride-stub" "$APP/Contents/MacOS/enhanced-joyride"
else
    install -m 755 "$WORK/build-prelinked/enhanced-joyride" "$APP/Contents/MacOS/enhanced-joyride"
fi

if [[ "$MODE" == "clean-room" ]]; then
    echo "== [4/6] Bundling clean-room runtime archives, lifter scripts, and relocatable Python"
    RT="$APP/Contents/Resources/runtime"
    mkdir -p "$RT/tools/pe" "$RT/src/hle" "$RT/external/pcrecomp/runtime/recomp32" "$RT/external/pcrecomp/tools"

    cp "$WORK/build-rt/libjoyride_runtime.a" "$WORK/build-rt/libwin32hle.a" "$RT/"
    cp "$FFMPEG_ROOT/lib/libavformat.a" "$FFMPEG_ROOT/lib/libavcodec.a" \
       "$FFMPEG_ROOT/lib/libswresample.a" "$FFMPEG_ROOT/lib/libavutil.a" "$RT/"

    GIT_SHA="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo dev)"
    RT_HASH="$(shasum -a 256 "$RT/libjoyride_runtime.a" | awk '{print substr($1, 1, 12)}')"
    echo "${VERSION}-${GIT_SHA}-${RT_HASH}" > "$RT/build-id.txt"

    cat > "$RT/link.json" <<'EOF'
{
  "exe": "enhanced-joyride-engine",
  "cflags": [],
  "libs": [
    "libjoyride_runtime.a",
    "libwin32hle.a",
    "libavformat.a",
    "libavcodec.a",
    "libswresample.a",
    "libavutil.a",
    "{frameworks}/libSDL3.0.dylib",
    "{frameworks}/libSDL3_ttf.0.dylib",
    "-lz",
    "-lbz2",
    "-liconv",
    "-lm",
    "-lpthread"
  ],
  "ldflags": [
    "-arch", "arm64",
    "-Wl,-rpath,{frameworks}"
  ]
}
EOF

    for s in lift.py unpack.py funcs.py pclift.py falsefuncs.py postlift.py link_game.py backdrops.py restore-gta1-ambience.py; do
        cp "$ROOT/tools/$s" "$RT/tools/$s"
    done
    cp "$ROOT/tools/pe/__init__.py" "$ROOT/tools/pe/pe.py" "$RT/tools/pe/"
    cp "$ROOT/src/hle/texfilter_inline.h" "$RT/src/hle/"
    cp "$ROOT/external/pcrecomp/runtime/recomp32/"*.h "$RT/external/pcrecomp/runtime/recomp32/"
    rsync -a --exclude '__pycache__' --exclude '*.pyc' \
        "$ROOT/external/pcrecomp/tools/" "$RT/external/pcrecomp/tools/"

    # Relocatable Python environment with pefile, capstone, unicorn
    PY_DST="$APP/Contents/Resources/python"
    if [[ -n "${JOYRIDE_PYTHON_HOME:-}" ]]; then
        echo "[package] Copying standalone Python from JOYRIDE_PYTHON_HOME=$JOYRIDE_PYTHON_HOME"
        cp -a "$JOYRIDE_PYTHON_HOME" "$PY_DST"
        rm -rf "$PY_DST"/lib/python3*/{test,tests,idlelib,tkinter,turtledemo,ensurepip,pydoc_data} \
               "$PY_DST"/lib/python3*/config-* "$PY_DST"/lib/python3*/site-packages/pip* \
               "$PY_DST"/share "$PY_DST"/include
        find "$PY_DST" -name '__pycache__' -prune -exec rm -rf {} +
    else
        VENV_PY="$ROOT/.venv/bin/python"
        if [[ ! -x "$VENV_PY" ]]; then
            echo "[package] ERROR: $VENV_PY not found and JOYRIDE_PYTHON_HOME is unset" >&2
            exit 1
        fi
        PYVER="$("$VENV_PY" -c 'import sys; print(f"{sys.version_info[0]}.{sys.version_info[1]}")')"
        BASE_PREFIX="$("$VENV_PY" -c 'import sys; print(sys.base_prefix)')"
        STDLIB="$("$VENV_PY" -c 'import sysconfig; print(sysconfig.get_paths()["stdlib"])')"
        VENV_SITE="$ROOT/.venv/lib/python${PYVER}/site-packages"

        mkdir -p "$PY_DST/bin" "$PY_DST/lib/python${PYVER}/site-packages"

        REAL_PY="$BASE_PREFIX/Resources/Python.app/Contents/MacOS/Python"
        if [[ ! -f "$REAL_PY" ]]; then
            REAL_PY="$BASE_PREFIX/bin/python${PYVER}"
        fi
        install -m 755 "$REAL_PY" "$PY_DST/bin/python3"
        ln -sf python3 "$PY_DST/bin/python"
        ln -sf python3 "$PY_DST/bin/python${PYVER}"

        if [[ -f "$BASE_PREFIX/Python" ]]; then
            install -m 755 "$BASE_PREFIX/Python" "$PY_DST/lib/libpython${PYVER}.dylib"
            install_name_tool -id "@rpath/libpython${PYVER}.dylib" "$PY_DST/lib/libpython${PYVER}.dylib"
            OLD_PYLIB="$(otool -L "$PY_DST/bin/python3" | awk '/Frameworks\/Python\.framework.*Python/ {print $1; exit}')"
            if [[ -n "$OLD_PYLIB" ]]; then
                install_name_tool -change "$OLD_PYLIB" "@executable_path/../lib/libpython${PYVER}.dylib" "$PY_DST/bin/python3"
            fi
        fi

        rsync -a \
            --exclude 'site-packages' \
            --exclude 'test' --exclude 'tests' \
            --exclude 'idlelib' --exclude 'tkinter' --exclude 'turtledemo' \
            --exclude 'ensurepip' --exclude 'pydoc_data' \
            --exclude 'config-*' \
            --exclude '__pycache__' --exclude '*.pyc' \
            "$STDLIB/" "$PY_DST/lib/python${PYVER}/"

        # Remove unused Homebrew-linked stdlib extensions (OpenSSL/SQLite/mpdecimal/Tk/Curses).
        # CPython's built-in _sha1/_sha2/_sha3/_md5/_blake2 handle hashlib with zero OpenSSL deps.
        rm -f "$PY_DST/lib/python${PYVER}/lib-dynload/"{_ssl,_hashlib,_sqlite3,_decimal,_tkinter,_curses,_curses_panel,_dbm,_gdbm}*.so

        for pkg in pefile.py peutils.py ordlookup capstone unicorn; do
            if [[ -e "$VENV_SITE/$pkg" ]]; then
                rsync -a --exclude '__pycache__' --exclude '*.pyc' "$VENV_SITE/$pkg" "$PY_DST/lib/python${PYVER}/site-packages/"
            else
                echo "[package] ERROR: required Python lifter package '$pkg' missing from $VENV_SITE" >&2
                exit 1
            fi
        done
        # Strip non-Darwin prebuilt libraries inside capstone/unicorn wheels if present
        find "$PY_DST/lib/python${PYVER}/site-packages" -type f \( -name '*.dll' -o -name '*.lib' -o -name '*.exe' \) -delete
    fi

    # Seed SDL3 & SDL3_ttf into Frameworks explicitly so clean-room link.json can link against them
    for seed_lib in libSDL3.0.dylib libSDL3_ttf.0.dylib; do
        SEED_PATH=""
        for cand in "/opt/homebrew/lib/$seed_lib" "/opt/homebrew/opt/sdl3/lib/$seed_lib" "/opt/homebrew/opt/sdl3_ttf/lib/$seed_lib" "/usr/local/lib/$seed_lib"; do
            if [[ -e "$cand" ]]; then
                SEED_PATH="$cand"
                break
            fi
        done
        if [[ -z "$SEED_PATH" ]]; then
            echo "[package] ERROR: could not locate $seed_lib to seed clean-room Frameworks" >&2
            exit 1
        fi
        cp -L "$SEED_PATH" "$APP/Contents/Frameworks/$seed_lib"
        chmod 755 "$APP/Contents/Frameworks/$seed_lib"
    done
else
    echo "== [4/6] Skipping clean-room runtime/Python staging (--prelinked mode)"
fi

echo "== [5/6] Bundling transitive dylibs, rewriting load paths, signing, and running leak gate"
chmod -R u+rwX,go+rX "$APP"

/usr/bin/python3 - "$APP" <<'PYEOF'
import os
import shutil
import stat
import subprocess
import sys

app = os.path.abspath(sys.argv[1])
contents = os.path.join(app, "Contents")
macos_dir = os.path.join(contents, "MacOS")
fw_dir = os.path.join(contents, "Frameworks")

SEARCH_DIRS = [
    "/opt/homebrew/lib",
    "/opt/homebrew/opt/sdl3/lib",
    "/opt/homebrew/opt/sdl3_ttf/lib",
    "/opt/homebrew/opt/libarchive/lib",
    "/opt/homebrew/opt/xz/lib",
    "/opt/homebrew/opt/brotli/lib",
    "/opt/homebrew/opt/freetype/lib",
    "/opt/homebrew/opt/harfbuzz/lib",
    "/opt/homebrew/opt/graphite2/lib",
    "/opt/homebrew/opt/glib/lib",
    "/opt/homebrew/opt/gettext/lib",
    "/opt/homebrew/opt/pcre2/lib",
    "/opt/homebrew/opt/libpng/lib",
    "/opt/homebrew/opt/lz4/lib",
    "/opt/homebrew/opt/zstd/lib",
    "/opt/homebrew/opt/libb2/lib",
    "/usr/local/lib",
]

def is_macho(path):
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    try:
        with open(path, "rb") as f:
            magic = f.read(4)
        return magic in (
            b"\xcf\xfa\xed\xfe",  # MH_MAGIC_64
            b"\xce\xfa\xed\xfe",  # MH_MAGIC
            b"\xca\xfe\xba\xbe",  # FAT_MAGIC
            b"\xbe\xba\xfe\xca",  # FAT_CIGAM
        )
    except OSError:
        return False

def otool_deps(path):
    out = subprocess.check_output(["/usr/bin/otool", "-L", path], text=True).splitlines()
    deps = []
    for line in out[1:]:
        s = line.strip()
        if not s:
            continue
        deps.append(s.split(" (", 1)[0])
    return deps

def otool_rpaths(path):
    out = subprocess.check_output(["/usr/bin/otool", "-l", path], text=True).splitlines()
    rpaths = []
    in_rpath = False
    for line in out:
        s = line.strip()
        if s == "cmd LC_RPATH":
            in_rpath = True
        elif in_rpath and s.startswith("path "):
            rpaths.append(s[5:].split(" (offset", 1)[0])
            in_rpath = False
    return rpaths

def is_system_dep(dep):
    return dep.startswith("/System/") or dep.startswith("/usr/lib/")

def resolve_dep_file(dep, origin_path):
    if dep.startswith("/"):
        if os.path.exists(dep):
            return os.path.realpath(dep)
        return None
    if dep.startswith("@rpath/") or dep.startswith("@loader_path/"):
        base = os.path.basename(dep)
        in_fw = os.path.join(fw_dir, base)
        if os.path.exists(in_fw):
            return in_fw
        local = os.path.join(os.path.dirname(origin_path), base)
        if os.path.exists(local):
            return local
        for d in SEARCH_DIRS:
            cand = os.path.join(d, base)
            if os.path.exists(cand):
                return os.path.realpath(cand)
    return None

def collect_machos():
    found = []
    for root_d, _, files in os.walk(contents):
        for fn in files:
            p = os.path.join(root_d, fn)
            if is_macho(p):
                found.append(p)
    return sorted(found)

# Iteratively copy all transitive non-system dylibs into Contents/Frameworks/
seen_fw = set(os.listdir(fw_dir))
changed = True
while changed:
    changed = False
    for m in collect_machos():
        deps = otool_deps(m)
        # Skip install ID (entry 0) for dylibs
        start_idx = 1 if m.endswith(".dylib") else 0
        for dep in deps[start_idx:]:
            if is_system_dep(dep):
                continue
            if dep.startswith("@executable_path/") or dep.startswith("@loader_path/"):
                # Already relative inside bundle unless pointing to missing lib
                if dep.startswith("@executable_path/"):
                    continue
            base = os.path.basename(dep)
            if base in seen_fw:
                continue
            # Do not pull internal Python dylibs (libpython / libcapstone / libunicorn) into Frameworks
            if base.startswith(("libpython", "libcapstone", "libunicorn")):
                continue
            src = resolve_dep_file(dep, m)
            if src and os.path.exists(src) and not src.startswith(app + os.sep):
                dst = os.path.join(fw_dir, base)
                shutil.copy2(src, dst)
                os.chmod(dst, 0o755)
                seen_fw.add(base)
                changed = True

# Rewrite install IDs and load commands across every Mach-O in the bundle
for m in collect_machos():
    os.chmod(m, os.stat(m).st_mode | stat.S_IWUSR)
    in_fw = os.path.dirname(m) == fw_dir
    in_macos = os.path.dirname(m) == macos_dir

    if in_fw:
        subprocess.check_call(["/usr/bin/install_name_tool", "-id", f"@rpath/{os.path.basename(m)}", m])

    deps = otool_deps(m)
    start_idx = 1 if m.endswith(".dylib") else 0
    for dep in deps[start_idx:]:
        if is_system_dep(dep):
            continue
        base = os.path.basename(dep)
        if base in seen_fw:
            if in_fw:
                new_dep = f"@loader_path/{base}"
            elif in_macos:
                new_dep = f"@rpath/{base}"
            else:
                rel_fw = os.path.relpath(fw_dir, os.path.dirname(m))
                new_dep = f"@loader_path/{rel_fw}/{base}"
            if dep != new_dep:
                subprocess.check_call(["/usr/bin/install_name_tool", "-change", dep, new_dep, m])

    # Strip any absolute Homebrew/local LC_RPATHs and ensure @executable_path/../Frameworks on Contents/MacOS/*
    rpaths = otool_rpaths(m)
    for rp in rpaths:
        if rp.startswith(("/opt/homebrew", "/usr/local", "/Users/")):
            subprocess.check_call(["/usr/bin/install_name_tool", "-delete_rpath", rp, m])
    if in_macos and "@executable_path/../Frameworks" not in rpaths:
        subprocess.check_call(["/usr/bin/install_name_tool", "-add_rpath", "@executable_path/../Frameworks", m])

print(f"[package] Bundled {len(seen_fw)} framework dylibs in Contents/Frameworks/")
PYEOF

# Inside-out ad-hoc code signing
echo "[package] Ad-hoc signing Mach-O binaries inside-out..."
while IFS= read -r -d '' f; do
    codesign --force --sign - "$f" >/dev/null 2>&1
done < <(find "$APP/Contents/Frameworks" "$APP/Contents/Resources" -type f \( -name '*.dylib' -o -name '*.so' \) -print0)

if [[ -f "$APP/Contents/Resources/python/bin/python3" ]]; then
    codesign --force --sign - "$APP/Contents/Resources/python/bin/python3" >/dev/null 2>&1
fi
codesign --force --sign - "$APP/Contents/MacOS/enhanced-joyride-setup" >/dev/null 2>&1
codesign --force --sign - "$APP/Contents/MacOS/enhanced-joyride" >/dev/null 2>&1
codesign --force --sign - "$APP" >/dev/null 2>&1

echo "[package] Verifying bundle code signature (codesign --verify --deep --strict)..."
codesign --verify --deep --strict "$APP"

# Hard Leak Gate: audit EVERY Mach-O file inside Enhanced Joyride.app
echo "[package] Running Hard Leak Gate (otool -L across every Mach-O inside Enhanced Joyride.app)..."
/usr/bin/python3 - "$APP" <<'PYEOF'
import os
import subprocess
import sys

app = os.path.abspath(sys.argv[1])
BAD_TOKENS = ("/opt/homebrew", "/usr/local", "/Users/", "libx264", "libx265", "libssl")
leaks = []
checked = 0

for root_d, _, files in os.walk(app):
    for fn in files:
        p = os.path.join(root_d, fn)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        with open(p, "rb") as f:
            magic = f.read(4)
        if magic not in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
            continue
        checked += 1
        out = subprocess.check_output(["/usr/bin/otool", "-L", p], text=True).splitlines()
        for line in out[1:]:
            dep = line.strip().split(" (", 1)[0]
            if any(tok in dep for tok in BAD_TOKENS):
                leaks.append((os.path.relpath(p, app), dep))
        lout = subprocess.check_output(["/usr/bin/otool", "-l", p], text=True).splitlines()
        in_rpath = False
        for line in lout:
            s = line.strip()
            if s == "cmd LC_RPATH":
                in_rpath = True
            elif in_rpath and s.startswith("path "):
                rp = s[5:].split(" (offset", 1)[0]
                if any(tok in rp for tok in BAD_TOKENS):
                    leaks.append((os.path.relpath(p, app), f"LC_RPATH={rp}"))
                in_rpath = False

if leaks:
    print(f"[package] FATAL: Leak Gate FAILED ({len(leaks)} forbidden references found):", file=sys.stderr)
    for rel, dep in leaks:
        print(f"  {rel}: {dep}", file=sys.stderr)
    sys.exit(1)

print(f"[package] Leak Gate PASSED ({checked} Mach-O files audited, 0 forbidden paths/libs).")
PYEOF

echo "== [6/6] Staging release zip archive"
if [[ -f "$MANIFEST_SRC" ]]; then
    cp "$MANIFEST_SRC" "$STAGE/recomplauncher.json"
fi

if [[ "$MODE" == "clean-room" ]]; then
    OUT_ZIP="$OUT_DIR/enhanced-joyride-macos-arm64-v${VERSION}.zip"
else
    OUT_ZIP="$OUT_DIR/enhanced-joyride-macos-arm64-prelinked-v${VERSION}.zip"
fi
rm -f "$OUT_ZIP"
ditto -c -k --norsrc "$STAGE" "$OUT_ZIP"
echo "[package] Release archive ready:"
ls -lh "$OUT_ZIP"
