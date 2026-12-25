#!/usr/bin/env python3
"""joyride: GTA's executable translated to C with pcrecomp, on Linux or
Windows. Everything it writes is derived from the game binary and lands in
the git-ignored gen/ directory (never shared: made on each player's machine).

  lift.py <path/to/Grand Theft Auto.exe> [--cc <C compiler>]     -> gen/wino/recomp
  lift.py <path/to/gta2.exe> [--cc <C compiler>]                 -> gen/gta2/recomp

GTA2 draws through two DLLs it loads itself (Dmavideo.dll, d3ddll.dll, from
its own folder): they are lifted too, each at its own base, and the three
merged into one set of files with one dispatch table. pcrecomp runs through
tools/pclift.py (more function starts: tables of code pointers). Then, for
either game, tools/falsefuncs.py (functions decoded from jump tables) and
tools/postlift.py.

Then every generated file is parsed as the build compiles it, with the C
compiler given (or CC, or gcc), so a lift that would not build stops here.
Runs with the Python it is started with (the AppImage's or the Windows
bundle's own, or the checkout's .venv), which has the tools' packages
(tools/requirements.txt). tools/lift.sh is the same, for a shell.
"""
import concurrent.futures
import hashlib
import os
import shutil
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
WANT_SHA1 = 'd36976d66599cd649bf24f8ccd45bda84c0ee3f8'   # the 2002 release (Steam's, Rockstar Classics')
GTA2_SHA1 = '646e1d479fa2aea12b3ff448fa23f6362f9e012f'   # GTA2 as Steam has it (Rockstar Classics, 2004)
GTA2_DLLS = ('Dmavideo.dll', 'd3ddll.dll')               # what it loads to draw (its registry's defaults)


def run(args, out_file=None, cwd=None):
    """a step, its output to a file (or through); stops at a failure"""
    with open(out_file, 'w') if out_file else open(os.devnull, 'w') as f:
        r = subprocess.run(args, cwd=cwd, stdout=f if out_file else None,
                           stderr=subprocess.STDOUT if out_file else None)
    if r.returncode:
        if out_file:
            with open(out_file, errors='replace') as f:
                sys.stdout.write(''.join(f.readlines()[-20:]))
        sys.exit(f'failed: {" ".join(os.path.basename(a) if i == 0 else a for i, a in enumerate(args))}')


def parse_check(cc, gen, jobs):
    pcr = os.path.join(ROOT, 'external', 'pcrecomp')
    files = sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c'))
    env = dict(os.environ, LC_ALL='C')

    def one(path):
        r = subprocess.run([cc, '-w', '-fsyntax-only', '-DRECOMP_MEM_BASE=0x100000000000ull',
                            '-I', os.path.join(pcr, 'runtime', 'recomp32'), '-I', os.path.join(ROOT, 'src', 'hle'),
                            '-include', os.path.join(gen, 'recomp_funcs.h'),
                            '-include', os.path.join(ROOT, 'src', 'hle', 'texfilter_inline.h'), path],
                           env=env, capture_output=True, text=True)
        return path, r.returncode, r.stderr
    bad = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        for path, code, err in ex.map(one, files):
            if code:
                bad.append(path)
                sys.stdout.write(err[-2000:])
    if bad:
        sys.exit(f'{len(bad)} generated files do not parse')
    print('all generated files parse')


def main(argv):
    args = list(argv[1:])
    cc = os.environ.get('CC') or shutil.which('clang') or shutil.which('gcc')
    out_override = None
    if '--cc' in args:
        i = args.index('--cc')
        cc = args[i + 1]
        del args[i:i + 2]
    if '--out' in args:
        i = args.index('--out')
        out_override = os.path.abspath(args[i + 1])
        del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    if cc and (os.sep in cc or '/' in cc):
        cc = os.path.abspath(cc)                         # Windows starts a program by a full path only
    exe = os.path.abspath(args[0])
    if not os.path.isfile(exe):
        sys.exit(f'no {exe}')
    py = sys.executable
    out = out_override or os.path.join(ROOT, 'gen', 'wino')  # GTA1 (GTA2: gen/gta2, below)
    pcr = os.path.join(ROOT, 'external', 'pcrecomp')
    if not os.path.isfile(os.path.join(pcr, 'tools', '__main__.py')):
        sys.exit('pcrecomp is missing: git submodule update --init')

    with open(exe, 'rb') as f:
        got = hashlib.sha1(f.read()).hexdigest()
    gta2 = os.path.basename(exe).lower() == 'gta2.exe'
    if gta2:
        if not out_override:
            out = os.path.join(ROOT, 'gen', 'gta2')
        if got != GTA2_SHA1:
            print(f'warning: {exe} is not the GTA2 joyride knows (sha1 {got})')
    elif got != WANT_SHA1:
        print(f'warning: {exe} is not the 2002 release (sha1 {got})')

    os.makedirs(out, exist_ok=True)
    modules = [exe]
    if gta2:
        here = os.path.dirname(os.path.abspath(exe))
        for d in GTA2_DLLS:                              # whatever the case of the name (Linux tells)
            found = [f for f in os.listdir(here) if f.lower() == d.lower()]
            if not found:
                sys.exit(f'no {os.path.join(here, d)}: GTA2 needs it')
            modules.append(os.path.join(here, found[0]))
        recomp = os.path.join(out, 'recomp')
        shutil.rmtree(recomp, ignore_errors=True)
        parts = []
        for m in modules:
            name = os.path.splitext(os.path.basename(m))[0].lower()
            print(f'translating {os.path.basename(m)}' + (' (a minute or two)' if m == exe else '')); sys.stdout.flush()
            part = os.path.join(out, 'modules', name)
            shutil.rmtree(part, ignore_errors=True)
            run([py, os.path.join(ROOT, 'tools', 'pclift.py'), m, part], os.path.join(out, f'lift-{name}.log'))
            parts.append(part)
        merge(parts, recomp)
    else:
        print('unpacking'); sys.stdout.flush()
        run([py, os.path.join(ROOT, 'tools', 'unpack.py'), exe, os.path.join(out, 'mine')], os.path.join(out, 'unpack.txt'))
        print('finding the functions'); sys.stdout.flush()
        run([py, os.path.join(ROOT, 'tools', 'funcs.py'), os.path.join(out, 'mine')], os.path.join(out, 'funcs.txt'))
        print('translating (a minute or two)'); sys.stdout.flush()
        recomp = os.path.join(out, 'recomp')
        run([py, os.path.join(ROOT, 'tools', 'pclift.py'), exe, recomp], os.path.join(out, 'lift.log'))
        with open(os.path.join(out, 'lift.log'), errors='replace') as f:
            sys.stdout.write(''.join(f.readlines()[-4:]))
    run([py, os.path.join(ROOT, 'tools', 'falsefuncs.py'), recomp] + modules)
    run([py, os.path.join(ROOT, 'tools', 'postlift.py'), recomp, '--game', 'gta2' if gta2 else 'gta1'])
    if cc:
        print('checking the generated files parse'); sys.stdout.flush()
        parse_check(cc, recomp, os.cpu_count() or 4)
    else:
        print('no C compiler: the parse check skipped')


def merge(parts, recomp):
    """several modules' generated C as one: the sources numbered on
    (recomp_0000.c...), the declarations and the dispatch table joined (each
    module has its own addresses: no two functions share a name)"""
    os.makedirs(recomp)
    decls, entries, n = [], [], 0
    for part in parts:
        for f in sorted(os.listdir(part)):
            src = os.path.join(part, f)
            if f == 'recomp_funcs.h':
                with open(src) as h:
                    decls += [l for l in h if l.startswith('void sub_')]
            elif f == 'recomp_dispatch.c':
                with open(src) as d:
                    entries += [l for l in d if l.lstrip().startswith('{ 0x')]
            elif f.startswith('recomp_') and f.endswith('.c'):
                shutil.copy(src, os.path.join(recomp, f'recomp_{n:04d}.c'))
                n += 1
    with open(os.path.join(recomp, 'recomp_funcs.h'), 'w') as h:
        h.write('/* joyride (tools/lift.py): the modules\' declarations, joined */\n#pragma once\n\n#include <stdint.h>\n\n')
        h.write(f'/* {len(decls)} recompiled functions */\n\n')
        h.writelines(decls)
    entries.sort(key=lambda l: int(l.split('0x', 1)[1].split('u', 1)[0], 16))
    with open(os.path.join(recomp, 'recomp_dispatch.c'), 'w') as d:
        d.write('/* joyride (tools/lift.py): the modules\' dispatch tables, joined, by address */\n\n')
        d.write('#include "recomp_types.h"\n#include "recomp_funcs.h"\n\n')
        d.write('const recomp_dispatch_entry_t recomp_dispatch_table[] = {\n')
        d.writelines(entries)
        d.write(f'}};\n\nconst uint32_t recomp_dispatch_count = {len(entries)};\n')
    print(f'{len(parts)} modules, {n} source files, {len(entries)} functions')

if __name__ == '__main__':
    main(sys.argv)
