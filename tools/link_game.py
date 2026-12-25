#!/usr/bin/env python3
"""joyride for a player who has no build tools: the game's generated code
(lift.py's gen/, made from their own executable) compiled and linked to
joyride's runtime, which comes prebuilt (the AppImage, the Windows bundle).

  link_game.py <the runtime's folder> [--game gta1|gta2] [--cc <C compiler>] [-o <out>]

The runtime's folder has link.json, written when it was built (by
tools/appimage.sh, tools/windows-bundle.sh), saying how its system links:

  { "exe": "joyride" | "joyride.exe",
    "cflags": [...]       the generated code's own, beside these always:
                          -O1 -w -DRECOMP_MEM_BASE=..., its headers
    "libs": [...]         in link order: files relative to the folder,
                          or -l names
    "ldflags": [...],       ({rt} in a flag or file: the folder)
    "beside": [...] }       files copied beside the exe (Windows: its DLLs)

The compiler: --cc, else CC, else the folder's cc/joyride-cc(.cmd), else
gcc. Output, in joyride's source folder: GTA (gen/wino) as build/joyride(.exe),
GTA2 (gen/gta2) as build/joyride-gta2(.exe).

On Windows the assembler and linker (binutils) take their paths in the
system's code page, and a user name beyond it (in joyride's folder,
%LOCALAPPDATA%, and TEMP) reached them as ????. So: run from the objects'
folder with paths relative to it, -pipe (no temporary .s), and TEMP, if it
is such a path, %ProgramData%/joyride/tmp (the linker's own temporary files:
it makes a relative TEMP whole again).
"""
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))


def ascii_runtime(rt, cc):
    """Windows: the runtime (and the compiler in it) where the linker can
    find them. GCC reads its own paths in UTF-8, but collect2 and ld take
    theirs in the system's code page: joyride unzipped into a folder beyond
    it (Cyrillic under a Western one) gave "collect2: cannot find 'ld'". A
    junction does not do (GCC finds its way back to the real folder), so a
    copy, once: %ProgramData%/joyride/rt-<hash>, made again when the
    runtime changes (its link.json)."""
    try:
        (rt + (cc or '')).encode('mbcs', 'strict')
        return rt, cc
    except UnicodeEncodeError:
        pass
    import hashlib
    with open(os.path.join(rt, 'link.json'), 'rb') as f:
        stamp = hashlib.sha1(f.read() + rt.encode('utf-8')).hexdigest()
    base = os.path.join(os.environ.get('PROGRAMDATA', 'C:\\ProgramData'), 'joyride')
    copy = os.path.join(base, 'rt-' + stamp[:10])
    try:
        copy.encode('mbcs', 'strict')
    except UnicodeEncodeError:
        return rt, cc                                    # nowhere better
    if not os.path.isfile(os.path.join(copy, '.made')):
        print(f'copying the runtime and compiler to {copy} (once: its own folder is beyond the code page)'); sys.stdout.flush()
        shutil.rmtree(copy, ignore_errors=True)
        shutil.copytree(rt, copy)
        with open(os.path.join(copy, '.made'), 'w') as f:
            f.write(rt + '\n')
    if cc and os.path.normcase(os.path.abspath(cc)).startswith(os.path.normcase(rt) + os.sep):
        cc = os.path.join(copy, os.path.relpath(cc, rt))
    return copy, cc


def main(argv):
    args = list(argv[1:])
    opt = {}
    for flag in ('--cc', '-o', '--game', '--gen', '--objdir'):
        if flag in args:
            i = args.index(flag)
            opt[flag] = args[i + 1]
            del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    rt = os.path.realpath(args[0])
    with open(os.path.join(rt, 'link.json')) as f:
        how = json.load(f)
    cc = opt.get('--cc') or os.environ.get('CC')
    for c in ('cc/joyride-cc', 'cc/joyride-cc.cmd', 'cc/bin/gcc.exe'):
        if not cc and os.path.isfile(os.path.join(rt, c)):
            cc = os.path.join(rt, c)
    cc = cc or shutil.which('clang') or shutil.which('gcc')
    if not cc:
        sys.exit('no C compiler')
    if os.sep in cc or '/' in cc:
        cc = os.path.abspath(cc)                         # Windows starts a program by a full path only

    game = opt.get('--game', 'gta1')
    if game not in ('gta1', 'gta2'):
        sys.exit(__doc__)
    gen = os.path.realpath(opt['--gen']) if '--gen' in opt else os.path.join(ROOT, 'gen', 'wino' if game == 'gta1' else 'gta2', 'recomp')
    srcs = sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c')) if os.path.isdir(gen) else []
    if not srcs:
        sys.exit(f'no generated code in {gen}: run tools/lift.py first')
    objdir = os.path.realpath(opt['--objdir']) if '--objdir' in opt else os.path.join(ROOT, 'build', 'gen' if game == 'gta1' else 'gen-gta2')
    os.makedirs(objdir, exist_ok=True)
    exe = how.get('exe', 'joyride')
    if game == 'gta2':
        exe = exe.replace('joyride', 'joyride-gta2')
    out = os.path.realpath(opt['-o']) if '-o' in opt else os.path.join(ROOT, 'build', exe)
    pcr = os.path.join(ROOT, 'external', 'pcrecomp')

    env = dict(os.environ)
    if os.name == 'nt':
        try:
            os.environ.get('TEMP', '').encode('mbcs', 'strict')
        except UnicodeEncodeError:
            tmp = os.path.join(os.environ.get('PROGRAMDATA', 'C:\\ProgramData'), 'joyride', 'tmp')
            os.makedirs(tmp, exist_ok=True)
            env.update(TMP=tmp, TEMP=tmp)
        rt, cc = ascii_runtime(rt, cc)

    def rel(p):                                          # Windows binutils needs relative paths for non-ASCII dirs; POSIX uses canonical absolute paths
        if os.name != 'nt':
            return os.path.realpath(p)
        try:
            return os.path.relpath(p, objdir)
        except ValueError:
            return p

    # the lifted game: -O1, quietly, as CMakeLists.txt's joyride_gen (its
    # defines too: the x87 stack as the runtime has it)
    opt_flags = ['-O2', '-mcpu=apple-m1', '-fcommon'] if sys.platform == 'darwin' else ['-O1']
    base = [cc, *opt_flags, '-w', '-pipe', '-DRECOMP_MEM_BASE=0x100000000000ull', '-DRECOMP_X87_RING',
            '-I', os.path.join(pcr, 'runtime', 'recomp32'), '-I', gen,
            '-include', os.path.join(gen, 'recomp_funcs.h'),
            '-include', os.path.join(ROOT, 'src', 'hle', 'texfilter_inline.h')] + how.get('cflags', [])
    print(f'compiling the game ({len(srcs)} files)'); sys.stdout.flush()

    def one(src):
        obj = os.path.splitext(os.path.basename(src))[0] + '.o'
        r = subprocess.run(base + ['-c', src, '-o', obj], cwd=objdir, env=env, capture_output=True, text=True)
        return src, obj, r.returncode, r.stderr
    objs, again = [], []
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as ex:
        for src, obj, code, err in ex.map(one, srcs):
            if code:
                again.append(src)
                continue
            print(f'  {os.path.basename(src)}'); sys.stdout.flush()
            objs.append(obj)
    # a file that failed among the others, once more on its own: GTA's are
    # big (40 MB of assembly each), and eight at once ran short (under Wine
    # the compiler's output reached the assembler cut off)
    for src in again:
        src, obj, code, err = one(src)
        if code:
            sys.stdout.write(err[-3000:])
            sys.exit(f'cannot compile {os.path.basename(src)}')
        print(f'  {os.path.basename(src)} (on its own)'); sys.stdout.flush()
        objs.append(obj)
    objs.sort()

    # joyride's runtime and what it links to, as its system does
    # the folder, where a flag wants a path: whole (GCC searches a relative
    # -B for nothing: joyride.exe linked without its UTF-8 manifest), unless
    # the code page cannot hold it
    frameworks = os.path.normpath(os.path.join(rt, '..', '..', 'Frameworks'))

    def sub(v):
        try:
            rt.encode('mbcs' if os.name == 'nt' else 'utf-8', 'strict')
            res = v.replace('{frameworks}', frameworks).replace('{rt}', rt)
        except UnicodeEncodeError:
            res = v.replace('{frameworks}', rel(frameworks)).replace('{rt}', rel(rt))
        if res.startswith('-Wl,-rpath,'):
            res = '-Wl,-rpath,' + os.path.normpath(res[len('-Wl,-rpath,'):])
        return res
    libs = [sub(l) if l.startswith('-') else rel(os.path.normpath(os.path.join(rt, sub(l)))) for l in how.get('libs', [])]
    os.makedirs(os.path.dirname(out), exist_ok=True)
    print(f'linking {out}'); sys.stdout.flush()
    r = subprocess.run([cc, '-pipe', '-o', rel(out)] + objs + libs + [sub(f) for f in how.get('ldflags', [])], cwd=objdir, env=env)
    if r.returncode:
        sys.exit('the link failed')
    for f in how.get('beside', []):                       # what it needs beside it (Windows: its DLLs)
        shutil.copy2(os.path.join(rt, sub(f)), os.path.dirname(out))
    print(f'joyride ready: {out}')


if __name__ == '__main__':
    main(sys.argv)
