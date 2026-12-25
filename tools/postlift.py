#!/usr/bin/env python3
"""Post-pass over pcrecomp's generated C (tools/lift.sh runs it).

    python3 tools/postlift.py gen/wino/recomp [--game gta1|gta2]

The back-edges are for any game; the splices (the texture filter, the row
table) are at GTA1's addresses, GTA1's only (--game, gta1 by default).

Adds RECOMP_BACKEDGE() before every branch back to an earlier instruction,
i.e. every loop. pcrecomp's generate.py does this; the default translator
(`python -m tools`) does not. Without it a loop that spins on a variable
another guest thread updates never lets that thread run: GTA's frame limiter
(0x0047DC96) waits on a counter its Miles timer callback advances, and the
timer thread waits for the machine the spinning loop holds.

The generated lines carry the instruction's address in their comment
(`/* 0x0047DC9C: jb 0x47dc96 */`), so a backward goto is recognisable from
the text alone. Idempotent: a line already preceded by RECOMP_BACKEDGE()
is left alone.

Also splices joyride's texture filter (src/hle/texfilter.c) into the
renderer's 32-bit span loops; see TEXHOOKS.
"""

import os
import re
import sys

# Bilinear texture filtering (src/hle/texfilter.c, docs/exe-3dfx.md).
# Per span loop: the texel fetch (`mov dh, byte ptr [ebx]`, after which
# joyride_bilerp32 gets the texel address, the two 16-bit coordinate
# fractions, the shading table and whether colour 0 is transparent), then
# the colour load whose register takes the blend.
#   A: affine quads, both coordinates step; fractions in the top halves of
#      eax (u) and ebp (v), read before they advance.
#   D: wall spans (horizontal, then vertical), u steps by ecx's top half,
#      v is fixed per span at [0x4B8C0C] (16.16); where the add comes
#      before the fetch the fraction is the one before it, ecx - eax.
#   The pixel about to be written is [edi], or [edi - 4] where the loop
#   has already stepped edi (0x49AA88).
TEXHOOKS = [
    # fetch,     colour,      reg,   pixel,     u fraction,          v fraction,        transparent
    (0x00499211, 0x00499217, "edx", "edi",     "eax >> 16",         "ebp >> 16",       0),
    (0x00499813, 0x0049981E, "edx", "edi",     "eax >> 16",         "ebp >> 16",       1),
    (0x0049AA88, 0x0049AA8C, "esi", "edi - 4", "ecx >> 16",         "MEM32(0x4B8C0C)", 0),
    (0x0049AB8A, 0x0049AB92, "esi", "edi",     "(ecx - eax) >> 16", "MEM32(0x4B8C0C)", 1),
    (0x0049AEDE, 0x0049AEE2, "esi", "edi",     "ecx >> 16",         "MEM32(0x4B8C0C)", 0),
    (0x0049AFEE, 0x0049AFF6, "esi", "edi",     "(ecx - eax) >> 16", "MEM32(0x4B8C0C)", 1),
]
TEXMARK = "joyride_tex"

# The A loops (0x496CF0) draw world lids (entry 0x497710, 64x64 tiles) and
# sprites (0x49787C, 0x4979C9: free-sized, packed in the page); the D loops
# (walls, 0x497035 and 0x497332) are tiles too. Each entry
# tells the filter which to clamp neighbours to.
TEXENTRY = {0x00497035: 1, 0x00497332: 1, 0x00497710: 1, 0x0049787C: 0, 0x004979C9: 0}


def texhook_lines():
    after = {}
    for fetch, col, reg, dst, fu, fv, tr in TEXHOOKS:
        # joyride_tex_record is inline (src/hle/texfilter_inline.h, force-included)
        after[fetch] = (f"{{ extern uint32_t joyride_texfilter; "
                        f"if (joyride_texfilter) joyride_tex_record({dst}, ebx, {fu}, {fv}, edx, {tr}); }}")
        after[col] = (f"{{ extern uint32_t joyride_texfilter, joyride_texc; "
                      f"if (joyride_texfilter == 1) {reg} = joyride_texc; }}")
    for a, tile in TEXENTRY.items():
        after[a] = f"{{ extern void joyride_tex_begin(uint32_t); joyride_tex_begin({tile}); }}"
    return after


TEXAFTER = texhook_lines()

# The screen size in play (src/hle/display.c, JOYRIDE_RES): the getter of
# the mode index (0x414D30 `mov al, byte ptr [0x503224]`), and the mode
# list filter (after 0x415415, before `cmp ecx, 0x640`: ecx the width,
# [esp + 0x18] the height), which may skip to its "keep" path 0x41545C.
TEXAFTER[0x00414D30] = ("{ extern uint32_t joyride_pick_mode(uint32_t); "
                        "SET_LO8(eax, joyride_pick_mode(LO8(eax))); }")
TEXAFTER[0x00415415] = ("{ extern int joyride_pick_mode_allowed(uint32_t, uint32_t); "
                        "if (joyride_pick_mode_allowed(ecx, MEM32(esp + 0x18))) goto L_0041545C; }")
# The camera (0x43BB30, 0x43C9C3: scale = view width * zoom / 320) and the
# y squash for non-4:3 modes (0x46456E), both made aspect-neutral when the
# size is joyride's: the scale follows the height, so wider shows more.
for _a in (0x0043BB30, 0x0043C9C3):
    TEXAFTER[_a] = ("{ extern uint32_t joyride_view_scale(uint32_t, uint32_t, uint32_t); "
                    "MEM32(ecx + 0x24) = joyride_view_scale(MEM32(ecx + 0xC), edi, edx); }")
TEXAFTER[0x0046456E] = ("{ extern int joyride_square_pixels(void); "
                        "if (joyride_square_pixels()) MEM8(ecx + 0x74F18C) = 0; }")
# The frame's safe point (src/platform/overlay.c): the frame limiter's first
# instruction, 0x47DC80 `mov al, byte ptr [0x502f34]`, once a frame in play.
TEXAFTER[0x0047DC80] = "{ extern void joyride_safe_point(void); joyride_safe_point(); }"
# Smooth motion (src/hle/smooth.c): around the game's own draw (after the
# update call 0x414999, after the draw call 0x41499E), and at the sprite
# object drawer's entry (0x47C050, object at [esp + 0x14] once it has
# reserved its locals) and exit (0x47C125, its locals released).
TEXAFTER[0x00414999] = "{ extern void joyride_smooth_begin(void); joyride_smooth_begin(); }"
TEXAFTER[0x0041499E] = "{ extern void joyride_smooth_end(void); joyride_smooth_end(); }"
TEXAFTER[0x0047C050] = ("{ extern void joyride_smooth_sprite_in(uint32_t); "
                        "joyride_smooth_sprite_in(MEM32(esp + 0x14)); }")
# The tile converter (0x49B044), before it writes the cache slot at
# [0x4B8C5C] (src/hle/texfilter.c: the GPU path keeps the old texels).
TEXAFTER[0x0049B044] = "{ extern void joyride_tex_overwrite(uint32_t); joyride_tex_overwrite(MEM32(0x4B8C5C)); }"
TEXAFTER[0x0047DC70] = "{ extern void joyride_smooth_tick(void); joyride_smooth_tick(); }"
TEXAFTER[0x0047C125] = "{ extern void joyride_smooth_sprite_out(void); joyride_smooth_sprite_out(); }"
# The hardware renderer (src/hle/hwrender.c): at the polygon fill and the
# two wall leaves, right after their first push; a captured quad skips the
# software (undo the push, return).
for _a, _f in ((0x00496CF0, "joyride_hw_polygon"), (0x0049A78C, "joyride_hw_hwall"), (0x0049ABDC, "joyride_hw_vwall")):
    TEXAFTER[_a] = (f"{{ extern int {_f}(void); "
                    f"if ({_f}()) {{ esp += 4; RECOMP_FLAGS_OUT(); esp += 4; return; }} }}")
# Controllers (src/platform/pad.c): the input reader 0x432E00 at 0x433141,
# its action word complete at [esp + 0xc]; the pad's changes are added to
# it there, then eax reloads it.
TEXAFTER[0x00433141] = ("{ extern void joyride_pad_input(uint32_t); "
                        "joyride_pad_input(esp + 0xC); eax = MEM32(esp + 0xC); }")
# MGL's mode size lookup (0x48B770), right after it stores the height
# (0x48BFE2 `mov [ecx], ebx`; the width went to [[esp + 0x420]]).
TEXAFTER[0x0048BFE2] = ("{ extern void joyride_mode_size(uint32_t, uint32_t); "
                        "joyride_mode_size(MEM32(esp + 0x420), ecx); }")
# The renderer's row table: the address of each screen row, [0x503228 +
# 4 * y], filled at each mode switch (0x497BFA). It has room for 1706 rows
# before the game's mode list at 0x504CD0, so taller screens (2160 rows)
# would overwrite that. joyride gives it a bigger one in guest memory
# (joyride_rows, src/hle/display.c): every indexed use is pointed there.
ROWS = (re.compile(r"(MEM32\(\w+ \* 4 \+ )0x503228\)"), r"\1joyride_rows)")
ROWS_M1 = (re.compile(r"(MEM32\(\w+ \* 4 \+ )0x503224\)"), r"\1joyride_rows - 4u)")

# The area around each view where peds (and cars) live, 0x43CA30: half
# width (height + 384) * 160 / zoom, half height 3/4 of it: a 4:3 screen's.
# Peds are made 64 pixels outside it and removed past it, so on a wider
# screen they pop in and out in view; joyride widens it to the view's
# shape (src/hle/display.c), once the half height is taken.
TEXAFTER[0x0043CA66] = ("{ extern uint32_t joyride_live_half_width(uint32_t, uint32_t); "
                        "extern uint32_t joyride_live_zoom(uint32_t); "
                        "eax = joyride_live_zoom(eax); edi = joyride_live_half_width(edi, esi); }")
# the same, each frame, in the camera update (0x43BB30; half width in ecx)
TEXAFTER[0x0043BB62] = ("{ extern uint32_t joyride_live_half_width(uint32_t, uint32_t); "
                        "extern uint32_t joyride_live_zoom(uint32_t); "
                        "eax = joyride_live_zoom(eax); ecx = joyride_live_half_width(ecx, esi); }")
# The renderer's count of blocks across and down for each level (0x43B7E0),
# before it is used: kept within its corner tables (src/hle/display.c).
TEXAFTER[0x0043B877] = ("{ extern void joyride_view_blocks(uint32_t); "
                        "joyride_view_blocks(ecx); ebp = MEM32(ecx); }")
# Progressive throttle (src/platform/pad.c): the player's car's engine force
# for this step is set (0x40A2E0: +0x188, from +0x14C when the throttle is
# on, a share of it backwards); scale it by how far the trigger is pressed.
TEXAFTER[0x0040A418] = ("{ extern void joyride_pad_throttle(uint32_t); joyride_pad_throttle(esi); }")
# joyride's camera zoom (src/hle/display.c): where the renderer reads the
# camera's height (0x43B620 the walls, 0x43B780 its copies for sprites,
# 0x43B7E0 the lids), it gets one raised or lowered so the street comes out
# at the zoomed size; the game's own camera is left alone.
for _a, _r in ((0x0043B63E, "edi"), (0x0043B7A0, "ecx"), (0x0043B805, "esi")):
    TEXAFTER[_a] = (f"{{ extern uint32_t joyride_zoom_height(uint32_t); {_r} = joyride_zoom_height({_r}); }}")
# Debug reports (src/platform/debug.c): each call of the car setup
# 0x4067C0 (x, y, z, heading, model, slot), right after it returns with its
# arguments still on the stack, so a car seen somewhere odd can be told by
# which of the game's spawners made it.
for _a in (0x00407439, 0x00407654, 0x0040780E, 0x004079FE, 0x00407B71, 0x00407C90, 0x00407D77):
    TEXAFTER[_a] = (f"{{ extern void joyride_debug_car_made(uint32_t, uint32_t); "
                    f"joyride_debug_car_made(0x{_a:X}u, esp); }}")
# London 1961's drive-bys (src/platform/driveby.c): the handler DONOWT
# shares with three other commands (0x44A88E), right after its first call,
# with the command's record in ebp or at [esp + 0x10] (the interpreter's
# switch, 0x447214; driveby.c checks which).
TEXAFTER[0x0044A88E] = "{ extern void joyride_script_nop(uint32_t, uint32_t); joyride_script_nop(ebp, esp); }"
# The direction arrows, drawn by the HUD (0x483390) as sprites (0x47BC00 on
# 0x784770, the objective's, and 0x784658): flagged for the GPU renderer,
# which draws them at the HUD's size (src/hle/hwrender.c).
for _a in (0x00483636, 0x00483653):
    TEXAFTER[_a] = "{ extern void joyride_hw_arrow(int); joyride_hw_arrow(1); }"
for _a in (0x0048363B, 0x00483658):
    TEXAFTER[_a] = "{ extern void joyride_hw_arrow(int); joyride_hw_arrow(0); }"
# .CMP 256x256 column-offset table ([0x5C1C1C]) bounds clamping: unlike the
# renderer sub_004389F0 (which clamps bx, by to 0..255), sub_00438900 (and its
# tail-inlined copy in sub_00471940), sub_00438950, and sibling column readers
# index [0x5C1C1C] without clamping. With modern expanded live-traffic radii,
# a car bounding box at y = 0 can query by = -1, stepping -0x400 bytes before
# the .CMP buffer base and faulting. Clamp bx, by to [0, 255] and validate bz.
TEXAFTER[0x0043890D] = (
    "{ extern int joyride_game; (void)joyride_game; "
    "int32_t _bx = (int32_t)MEM32(esp + 4), _by = (int32_t)MEM32(esp + 8), _bz = (int32_t)MEM32(esp + 0xC); "
    "if ((uint32_t)_bz >= 6u) goto L_00438947; "
    "if (_bx < 0) _bx = 0; else if (_bx > 255) _bx = 255; "
    "if (_by < 0) _by = 0; else if (_by > 255) _by = 255; "
    "eax = (uint32_t)((_by << 8) + _bx); }"
)
TEXAFTER[0x00438962] = (
    "{ extern int joyride_game; (void)joyride_game; "
    "int32_t _bx = (int32_t)MEM32(esp + 8), _by = (int32_t)MEM32(esp + 0xC), _bz = (int32_t)MEM32(esp + 0x10); "
    "if ((uint32_t)_bz >= 6u) { SET_LO8(eax, 0); ebx = POP32_VAL(esp); RECOMP_FLAGS_OUT(); esp += 4; return; } "
    "if (_bx < 0) _bx = 0; else if (_bx > 255) _bx = 255; "
    "if (_by < 0) _by = 0; else if (_by > 255) _by = 255; "
    "eax = (uint32_t)((_by << 8) + _bx); }"
)
for _a, _r in (
    (0x00437B16, "eax"),
    (0x0043865D, "eax"),
    (0x004387C6, "ecx"),
    (0x00438819, "ecx"),
    (0x004388B6, "ecx"),
    (0x00439586, "eax"),
):
    TEXAFTER[_a] = f"{{ extern int joyride_game; (void)joyride_game; {_r} &= 0xFFFFu; }}"
ADDR = re.compile(r"/\* 0x([0-9A-F]{8}): ")

GOTO = re.compile(r"goto L_([0-9A-F]{8});.*/\* 0x([0-9A-F]{8}): (j\w*|loop\w*) ")


SPLICE = re.compile(r"^\s*\{ extern .*joyride_")

# Instructions pcrecomp leaves out ("UNIMPLEMENTED", a no-op), done here, for
# any game. pushaw/popaw, the 16-bit pusha/popa: GTA2's CPU-speed check
# (0x004C3856) brackets rdtsc with them and stores the count in the words
# pushaw made room for; as no-ops the stores landed on the caller's saved
# esi, and a static constructor (0x00560C80) read through garbage.
LO16 = "{r} = ({r} & 0xFFFF0000u) | MEM16(esp + {o}u);"
UNIMPL = {
    "pushaw": "{ uint32_t _sp = esp; esp -= 16u; MEM16(esp + 14u) = (uint16_t)eax; MEM16(esp + 12u) = (uint16_t)ecx; "
              "MEM16(esp + 10u) = (uint16_t)edx; MEM16(esp + 8u) = (uint16_t)ebx; MEM16(esp + 6u) = (uint16_t)_sp; "
              "MEM16(esp + 4u) = (uint16_t)ebp; MEM16(esp + 2u) = (uint16_t)esi; MEM16(esp) = (uint16_t)edi; }",
    "popaw": "{ " + " ".join(LO16.format(r=r, o=o) for r, o in (("edi", 0), ("esi", 2), ("ebp", 4), ("ebx", 8),
                                                              ("edx", 10), ("ecx", 12), ("eax", 14)))
             + " esp += 16u; }",
}
# Lifted functions joyride wraps: renamed sub_X_lifted, and joyride's own
# sub_X (src/hle/gta2_hooks.c) runs around it. The game's code calls
# sub_X as before, so the wrapper sees every call.
WRAPS = {
    "gta2": [0x0041E7A0,       # the camera's view: its rectangle, at the zoom's height (gta2_hooks.c)
             0x004BE060,       # a sprite and its shadow: the shadow's offset, at the drawn size
             0x004C82C0,       # an arrow round the player: where it is, at the drawn size
             0x004CBA50,       # a HUD picture drawn: counted, for the arrows the map shows (map.c)
             0x00462A30,       # the step, the frame, the controls, as due: frames between steps
             0x00461960,       # the frame drawn and shown: the game's own, a step back
             0x004C9430,       # the briefs drawn: at the screen's foot, on a wide one too
             0x0046BB90],      # a corner to the frame's list: looked up by a hash
}
UNIMPL_LINE = re.compile(r"^(\s*); /\* UNIMPLEMENTED: (\w+)  \*/ (/\* 0x[0-9A-F]{8}: .*)$")


def process(path: str, gta1: bool = True, wraps=()) -> int:
    with open(path) as f:
        original = f.readlines()
    as_read = list(original)
    for va in wraps:                                                # renamed; joyride's sub_X wraps it
        head = f"void sub_{va:08X}(void) {{\n"
        original = [f"void sub_{va:08X}_lifted(void) {{\n" if l == head else l for l in original]
    lines = [l for l in original if not SPLICE.match(l)]            # joyride's splices are redone
    out, added = [], 0
    hooked = 0
    for i, line in enumerate(lines):
        u = UNIMPL_LINE.match(line)
        if u and u.group(2) in UNIMPL:
            line = f"{u.group(1)}{UNIMPL[u.group(2)]} {u.group(3)}\n"
            added += 1
        for pat, rep in ((ROWS, ROWS_M1) if gta1 else ()):
            line = pat.sub(rep, line)
        m = GOTO.search(line)
        if m and int(m.group(1), 16) <= int(m.group(2), 16):
            prev = out[-1] if out else ""
            if "RECOMP_BACKEDGE()" not in prev:
                indent = line[:len(line) - len(line.lstrip())]
                out.append(f"{indent}RECOMP_BACKEDGE();\n")
                added += 1
        if gta1 and ("/* 0x0046B2F7: je 0x46b4bd */" in line or "/* 0x0046BDA2: je 0x46c3f7 */" in line):
            indent = line[:len(line) - len(line.lstrip())]
            out.append(f"{indent}{{ extern int joyride_trams_enabled(void); if (joyride_trams_enabled()) _flag_b = 0xFF000000u; }}\n")
            hooked += 1
        out.append(line)
        a = ADDR.search(line)
        if gta1 and a and int(a.group(1), 16) in TEXAFTER and line.lstrip().startswith(("SET_HI8", "SET_LO8(eax, MEM8(0x503224))", "SET_LO8(eax, MEM8(0x502F34))", "RECOMP_CALL(sub_00430B20)", "RECOMP_CALL(sub_004749C0)", "RECOMP_CALL(sub_0047BC00)", "PUSH32(esp, 0x00784770u)", "PUSH32(esp, 0x00784658u)", "RECOMP_CALL(sub_004067C0)", "ebp = MEM32(ecx);", "RECOMP_CALL(sub_00430D40)",
        "esp = esp - 0x10u", "esp = esp + 0x10u", "PUSH32(esp, esi)", "eax = MEM32(0x775580)", "edi = MEM32(0x4B8C58)", "eax = MEM32(esp + 0xC)", "esp = esp + 0x10u", "MEM32(ecx) = ebx", "MEM32(ecx + 0x24) = edx", "MEM8(ecx + 0x74F18C)", "edx =", "esi =", "PUSH32(esp, ebp)", "/* cmp MEM16(esi + 0x22), 0x25u */", "ecx = MEM32(eax + 0x18)", "edi = MEM32(ecx + 0x18)", "ecx = MEM32(0x5C1C1C)", "eax = MEM32(0x5C1C1C)", "eax = eax + edx;")):
            if True:
                indent = line[:len(line) - len(line.lstrip())]
                out.append(f"{indent}{TEXAFTER[int(a.group(1), 16)]}\n")
                hooked += 1
    process.hooked = getattr(process, "hooked", 0) + hooked
    added += hooked
    if out != as_read:
        tmp = path + ".tmp"
        with open(tmp, "w") as f:
            f.writelines(out)
        os.replace(tmp, path)
    return added


def main() -> int:
    args = sys.argv[1:]
    game = "gta1"
    if "--game" in args:
        i = args.index("--game")
        game = args[i + 1]
        del args[i:i + 2]
    d = args[0] if args else "gen/wino/recomp"
    total = 0
    for name in sorted(os.listdir(d)):
        if name.startswith("recomp_0") and name.endswith(".c"):
            total += process(os.path.join(d, name), game == "gta1", WRAPS.get(game, ()))
    hooked = getattr(process, "hooked", 0)
    print(f"postlift: {total - hooked} loop back-edges given a RECOMP_BACKEDGE(), {hooked} joyride splices")
    return 0


if __name__ == "__main__":
    sys.exit(main())
