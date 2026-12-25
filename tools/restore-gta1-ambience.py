#!/usr/bin/env python3
"""
restore-gta1-ambience.py - put GTA 1's real on-foot city sounds back.

WHAT:  Copies two music tracks (the street ambience and the police scanner)
       from YOUR OWN retail Grand Theft Auto CD image into joyride's mods
       folder.

WHY:   The free Rockstar Classics / Steam version of GTA 1 ships two broken
       files: Music/Track9.wav and Music/Track10.wav are both the same looping
       police siren. The game plays Track10.wav whenever you are on foot, so
       instead of city noise you get an endless "nee-naw". joyride mutes that
       siren automatically, which leaves you with silence on foot. The original
       1997 CD has the correct recordings (CD audio tracks 10 and 11).

HOW:   It reads the CD audio straight out of the image (no burning, no
       mounting), checks it really is the ambience and not the siren, and
       writes two .wav files. Your game install is never touched.

WHERE: Output goes to ~/.local/share/joyride/mods/gta1/Music/
       (or $XDG_DATA_HOME/joyride/mods/gta1/Music/). joyride's mods folder
       overrides game files without modifying them. Delete the two files to
       undo.

WHEN:  Run it once, any time after installing GTA 1. Takes a few seconds.

Accepted inputs (any one):
  * the .zip of a BIN/CUE image (e.g. "Grand Theft Auto (USA) (Rev 1).zip")
  * a .cue file (single .bin or one .bin per track)
  * a folder holding the .cue and .bin files
  * a folder of ripped audio tracks named like "Track 10.wav"/"10 Audio Track.aiff"

Usage:
  python3 tools/restore-gta1-ambience.py "/path/to/Grand Theft Auto (USA).zip"
"""
import io
import os
import re
import struct
import sys
import tempfile
import wave
import zipfile

SECTOR = 2352                      # bytes per raw CD sector (audio: 588 stereo s16 frames)
RATE = 44100
WANT = {10: "Track9.wav",          # CD track 10: police scanner -> radio "Police Scanner"
        11: "Track10.wav"}         # CD track 11: street ambience -> on foot


def msf_to_sectors(msf):
    m, s, f = (int(x) for x in msf.split(":"))
    return (m * 60 + s) * 75 + f


def parse_cue(text):
    """-> list of (file_name, track_no, type, index01_sectors, index00_sectors_or_None)"""
    out, cur_file, cur = [], None, None
    for raw in text.splitlines():
        line = raw.strip()
        m = re.match(r'FILE\s+"(.+)"\s+\w+', line, re.I) or re.match(r"FILE\s+(\S+)\s+\w+", line, re.I)
        if m:
            cur_file = m.group(1)
            continue
        m = re.match(r"TRACK\s+(\d+)\s+(\S+)", line, re.I)
        if m:
            cur = [cur_file, int(m.group(1)), m.group(2).upper(), None, None]
            out.append(cur)
            continue
        m = re.match(r"INDEX\s+(\d+)\s+(\d+:\d+:\d+)", line, re.I)
        if m and cur is not None:
            if int(m.group(1)) == 1:
                cur[3] = msf_to_sectors(m.group(2))
            elif int(m.group(1)) == 0:
                cur[4] = msf_to_sectors(m.group(2))
    return out


def tracks_from_cue(cue_text, open_bin):
    """open_bin(name) -> bytes. Returns {track_no: pcm_bytes} for the tracks we want."""
    entries = parse_cue(cue_text)
    result = {}
    for i, (fname, no, kind, idx1, _idx0) in enumerate(entries):
        if no not in WANT or kind != "AUDIO" or idx1 is None:
            continue
        data = open_bin(fname)
        start = idx1 * SECTOR
        nxt = entries[i + 1] if i + 1 < len(entries) else None
        if nxt and nxt[0] == fname:        # single-bin image: up to the next track's pregap
            end_sec = nxt[4] if nxt[4] is not None else nxt[3]
            end = end_sec * SECTOR
        else:
            end = len(data)
        result[no] = data[start:end]
    return result


def from_zip(path):
    z = zipfile.ZipFile(path)
    cues = [n for n in z.namelist() if n.lower().endswith(".cue")]
    if not cues:
        sys.exit("No .cue file inside %s - is this a BIN/CUE image of the GTA 1 CD?" % path)
    base = os.path.dirname(cues[0])
    names = {os.path.basename(n).lower(): n for n in z.namelist()}

    def open_bin(fname):
        n = names.get(os.path.basename(fname).lower())
        if not n:
            sys.exit("The .cue mentions %s but it is not in the zip." % fname)
        return z.read(n)

    return tracks_from_cue(z.read(cues[0]).decode("latin-1"), open_bin)


def from_cue(path):
    folder = os.path.dirname(os.path.abspath(path))
    listing = {f.lower(): f for f in os.listdir(folder)}

    def open_bin(fname):
        f = listing.get(os.path.basename(fname).lower())
        if not f:
            sys.exit("The .cue mentions %s but it is not next to it in %s." % (fname, folder))
        with open(os.path.join(folder, f), "rb") as fh:
            return fh.read()

    with open(path, "r", encoding="latin-1") as fh:
        return tracks_from_cue(fh.read(), open_bin)


def from_ripped_folder(folder):
    """Already-ripped tracks: 'Track 10.wav', '10 Audio Track.aiff', '(Track 11).bin', ..."""
    result = {}
    for f in os.listdir(folder):
        m = re.search(r"(?:track\s*0?(\d+))|(?:^0?(\d+)\s)", f, re.I)
        if not m:
            continue
        no = int(m.group(1) or m.group(2))
        if no not in WANT:
            continue
        p = os.path.join(folder, f)
        low = f.lower()
        if low.endswith(".wav"):
            with wave.open(p, "rb") as w:
                if w.getsampwidth() != 2 or w.getnchannels() != 2:
                    continue
                result[no] = w.readframes(w.getnframes())
        elif low.endswith((".aif", ".aiff", ".aifc")):
            import aifc  # stdlib up to Python 3.12
            with aifc.open(p, "rb") as a:
                pcm = a.readframes(a.getnframes())
            result[no] = b"".join(pcm[i + 1:i + 2] + pcm[i:i + 1] for i in range(0, len(pcm) - 1, 2))  # big -> little endian
        elif low.endswith(".bin"):
            with open(p, "rb") as fh:
                result[no] = fh.read()[2 * 75 * SECTOR:]  # per-track .bin: skip the 2 s pregap
    return result


def looks_like_siren(pcm):
    """The broken Rockstar Classics files repeat a 0.59 s two-tone siren cycle."""
    frames = len(pcm) // 4
    start, n_hops, hop = 5 * RATE, 800, RATE // 100
    if frames < start + n_hops * hop:
        return False
    env = []
    for i in range(n_hops):
        off = (start + i * hop) * 4
        smp = struct.unpack_from("<%dh" % (hop * 2), pcm, off)[0::2]
        env.append(sum(v * v for v in smp) / hop)
    mean = sum(env) / len(env)
    e = [v - mean for v in env]
    var = sum(v * v for v in e) or 1.0
    best = max(sum(e[i] * e[i + lag] for i in range(len(e) - lag)) / var for lag in range(56, 63))
    return best > 0.75


def resolve_data_dir(cli_data_dir=None):
    if cli_data_dir:
        return os.path.expanduser(cli_data_dir)
    override = os.environ.get("JOYRIDE_DATA_DIR")
    if override:
        return os.path.expanduser(override)
    xdg = os.environ.get("XDG_DATA_HOME")
    if xdg:
        return os.path.join(os.path.expanduser(xdg), "enhanced-joyride")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Application Support/EnhancedJoyride")
    return os.path.expanduser("~/.local/share/enhanced-joyride")


def main():
    args = list(sys.argv[1:])
    cli_data_dir = None
    src_arg = None
    i = 0
    while i < len(args):
        a = args[i]
        if a in ("-h", "--help"):
            print(__doc__)
            sys.exit(0)
        elif a == "--data-dir" and i + 1 < len(args):
            cli_data_dir = args[i + 1]
            i += 2
        elif a.startswith("--data-dir="):
            cli_data_dir = a[len("--data-dir="):]
            i += 1
        elif src_arg is None and not a.startswith("-"):
            src_arg = a
            i += 1
        else:
            print(__doc__)
            sys.exit(1)
    if not src_arg:
        print(__doc__)
        sys.exit(1)
    src = os.path.expanduser(src_arg)
    if not os.path.exists(src):
        sys.exit("Not found: %s" % src)

    if os.path.isdir(src):
        cues = [f for f in os.listdir(src) if f.lower().endswith(".cue")]
        tracks = from_cue(os.path.join(src, cues[0])) if cues else from_ripped_folder(src)
    elif src.lower().endswith(".zip"):
        tracks = from_zip(src)
    elif src.lower().endswith(".cue"):
        tracks = from_cue(src)
    else:
        sys.exit("Give me a .zip, a .cue, or a folder with the CD's tracks (see --help).")

    missing = [n for n in WANT if n not in tracks]
    if missing:
        sys.exit("Could not find CD audio track(s) %s in %s.\n"
                 "This needs the original GTA 1 PC CD (data track + 10 audio tracks)." % (missing, src))

    amb = tracks[11]
    secs = len(amb) / (4 * RATE)
    if not 55 <= secs <= 90:
        sys.exit("CD track 11 is %.0f s long; the GTA 1 street ambience is about 72 s. Wrong disc?" % secs)
    if looks_like_siren(amb):
        sys.exit("CD track 11 is the looping siren too - this image has the same bad audio as Rockstar Classics.")

    data_root = resolve_data_dir(cli_data_dir)
    dst = os.path.join(data_root, "mods", "gta1", "Music")
    os.makedirs(dst, exist_ok=True)
    for no, name in WANT.items():
        pcm = tracks[no]
        pcm = pcm[: len(pcm) // 4 * 4]
        out = os.path.join(dst, name)
        with wave.open(out, "wb") as w:
            w.setnchannels(2)
            w.setsampwidth(2)
            w.setframerate(RATE)
            w.writeframes(pcm)
        label = "street ambience (plays on foot)" if no == 11 else "police scanner (radio)"
        print("  wrote %-11s %5.1f s  <- CD track %d, %s" % (name, len(pcm) / (4 * RATE), no, label))
    print("Done. GTA 1 city sounds restored in:\n  %s\n"
          "Enhanced Joyride uses them automatically (F1 > Gameplay > Mods folder must be On, the default).\n"
          "To undo, delete those two files." % dst)


if __name__ == "__main__":
    main()
