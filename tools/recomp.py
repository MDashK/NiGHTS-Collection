"""Static SH-2 -> C recompiler for NiGHTS / Christmas NiGHTS.

python recomp.py GAME FILES_DIR PRS_DIR OUT_DIR
Generates OUT_DIR/<module>_NN.c (one C function per guest function), funcs.h (prototypes),
modules.c (per-module function tables for the runtime's dispatcher) and files.cmake.

Translation rules (see src/runtime/gen.h and sh2.h for the contract):
  * guest registers used by a function live in locals r0..r15 and t, written back (SAVE) and
    reloaded (LOAD) around calls, scheduler points and returns;
  * delay slots are emitted before the branch; the branch condition / target is taken first;
  * PC-relative loads are folded to constants (the literal pools are read from the image), except
    the literals the game rewrites at run time, which are read from memory: those of its patch
    tables (find_patches.py) and the variables it keeps in literal pools (literals_taken());
  * an instruction the game rewrites at run time (find_patches.py: the games switch their
    projection code between "sub", "add" and "nop" by video mode) is a switch on the word in
    memory over the variants its patch tables hold; anything else there runs in the interpreter;
  * a function whose first instructions the game overwrites directly (entries_written(): "rts" /
    "nop" at the entry of the model renderers, the bt / bf of the face test) starts with a check
    of those words: if they are not the image's, the function runs in the interpreter;
  * calls to known functions of the same module or of the main program are direct C calls, calls
    into the overlay area from elsewhere and calls through registers go through rt_dispatch();
  * a branch backwards and an SR write are scheduler points (POLL);
  * an idle loop (Gen.idle_loop: a loop that only reads memory and computes the same at every
    pass, like the games' waits for the VBlank interrupt's flag) skips the passes left before the
    scheduler's next point at once (gen.h's IDLE_SKIP): the same cycle, the same registers.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sh2dec import branch_target, decode  # noqa: E402
import analyze  # noqa: E402
import find_patches  # noqa: E402

FUNCS_PER_FILE = 150


def fname(prefix, mod, a):
    return '%s_%s_%08X' % (prefix, mod.name, a)


WARNED = set()        # branches rewritten at run time, reported once
IDLE_LOOPS = []       # (module, loop start) of the idle loops found (Gen.idle_loop)


def load_patches(prog):
    """The words the game rewrites at run time (find_patches.py), as
    ({(module, byte address)}, {(module, word address): {16-bit words it can hold}})."""
    nbytes, words = set(), {}
    for (mod, a), (n, values, _) in find_patches.find(prog).items():
        for k in range(n):
            nbytes.add((mod, a + k))
        for v in values:
            if n == 2:
                words.setdefault((mod, a), set()).add(v & 0xFFFF)
            else:
                words.setdefault((mod, a), set()).add(v >> 16)
                words.setdefault((mod, a + 2), set()).add(v & 0xFFFF)
    return nbytes, words


def literals_taken(prog, funcs):
    """The literals the code can write as variables: those whose address it takes, with a pointer
    literal ("mov.l @(disp,pc),r3 / mov.l r0,@r3": Christmas NiGHTS sets the bound at 0x06024C60
    that its renderer loads pc-relative) or with mova (the movie players keep their sound
    decoder's state in their literal pool: "mova @(lit),r0 / mov.l r10,@r0 / mov.l r9,@-r0").
    Only an address that is itself a literal counts (pointers to code and mova of resume points
    and jump tables do not), and then the literals from 32 bytes below to 64 above it (accesses
    through that register: @-Rn, @(disp,Rn)). {(module, byte address)}, no instruction bytes."""
    lit, code, taken = {}, {}, []
    for (mn, _), f in funcs.items():
        if f.bad or not f.body:
            continue
        lb, cb = lit.setdefault(mn, set()), code.setdefault(mn, set())
        for a, ins in f.body.items():
            cb.update((a, a + 1))
            if ins.fmt == 'pcrel':
                t = branch_target(ins, a)
                lb.update(range(t, t + (4 if ins.mn == 'mov.l' else 2)))
                if ins.mn == 'mov.l' and f.mod.valid(t + 3):
                    taken.append((f.mod, f.mod.r32(t) & 0x07FFFFFF))
            elif ins.fmt == 'mova':
                taken.append((f.mod, branch_target(ins, a)))
        for a in f.slots:
            cb.update((a, a + 1))
    out = set()
    for mod, p in taken:
        home = prog.home(mod, p)
        if home is None or p not in lit.get(home.name, ()):
            continue
        lb, cb = lit[home.name], code.get(home.name, set())
        out.update((home.name, b) for b in range(p - 32, p + 64) if b in lb and b not in cb)
    return out


def entries_written(prog, funcs):
    """Function entries the game overwrites with a plain store through a pointer literal loaded
    just before ("mov.l @(disp,pc),r4 / mov.w r0,@r4"): both games turn the entries of their
    model renderers into "rts" or back into "nop" for every pass of a frame (0x06004F24 in NiGHTS),
    and flip the "bt" / "bf" of the face test (0x0601F836, 0x06020066) for mirrored models. Those
    addresses are entries because their pointers are literals (so are a few variables next to code,
    which the analysis takes as entries and nothing calls: a check there costs nothing).
    {(module, entry): bytes to check (2 or 4)}."""
    out = {}
    for (mn, _), f in funcs.items():
        if f.bad or not f.body:
            continue
        for a, ins in f.body.items():
            if ins.fmt != 'pcrel' or ins.mn != 'mov.l' or not f.mod.valid(branch_target(ins, a) + 3):
                continue
            v = f.mod.r32(branch_target(ins, a)) & 0x07FFFFFF
            for k in (2, 4):                    # the store, right after or one instruction later
                if a + k not in f.body:
                    break
                op = f.mod.r16(a + k)
                if op >> 12 == 2 and (op & 0xF) <= 2 and (op >> 8) & 15 == ins.n:
                    home = prog.home(f.mod, v)
                    e = v & ~1
                    if home is not None and (home.name, e) in funcs and not funcs[(home.name, e)].bad:
                        n = 4 if (op & 0xF) == 2 else 2
                        out[(home.name, e)] = max(n, out.get((home.name, e), 2))
                    break
    return out


def words_written(prog, funcs):
    """Instructions rewritten one or two at a time through a pointer literal and a displacement ("mov.l
    @(lit),r5 / mov.w r0,@(0,r5) / mov.w r0,@(2,r5)", r0 from "mov.w @r4,r0" with r4 a pointer literal of
    the same function). Found with test 41 (t44): the start of a stage (0601EB14 in NiGHTS) makes the two
    "nop" before the "shar r6" x3 of the depth-sorted lists' inserts (0601F1EC master, 0601F2A6 slave)
    into two more "shar r6" for the last boss, whose far backgrounds (one for each of his attacks) then fall
    inside the lists' 512 buckets; Christmas NiGHTS does it in its stage 7 (060233A8, 06023480 USA).
    Without them the buckets went past the tables: the crash of test 37, then (t40 to t43, those polygons
    dropped: 'sortcap' below) no backgrounds. {(module, address): {words it can hold}}."""
    body = {}
    for (mn, _), f in funcs.items():
        if not f.bad and f.body:
            body.setdefault(mn, set()).update(f.body)
    out = {}
    for (mn, _), f in funcs.items():
        if f.bad or not f.body:
            continue
        lits = []
        for a, ins in f.body.items():
            if ins.fmt == 'pcrel' and ins.mn == 'mov.l' and f.mod.valid(branch_target(ins, a) + 3):
                lits.append((a, ins.n, f.mod.r32(branch_target(ins, a)) & 0x07FFFFFF))
        values = set()
        for a, n, v in lits:
            home = prog.home(f.mod, v)
            if home is not None and any(b in f.body and f.mod.r16(b) == 0x6001 | n << 4 for b in range(a + 2, a + 18, 2)):
                values.add(home.r16(v))         # mov.w @Rn,r0
        if not values:
            continue
        for a, n, v in lits:
            home = prog.home(f.mod, v)
            for b in (a + 2, a + 4):
                if home is None or b not in f.body or f.mod.r16(b) & 0xFFF0 != 0x8100 | n << 4:
                    break
                t = v + 2 * (f.mod.r16(b) & 15)
                if t in body.get(home.name, ()) and home.r16(t) == 0x0009:
                    out.setdefault((home.name, t), set()).update(values)
    return out


# Widescreen (vdp1.c vdp1_ws): the games cull what lies past the screen's half-width, 176 dots from the
# centre. Where that bound only decides what is drawn (and not also where), it is widened by the
# runtime's margin (gen.h rt_ws_x: 0 in 4:3, the same code as before): a projected point's test, the
# ground job's 8-corner block test (mov #88 then shll: 88 + half the margin) and its 4-vertex cell
# test (r4 = 176, also the centre added after it: only the comparisons and the negation).
WS_TUNE = {
    ('n', 'main', 0x0600D964): ('imm', 'r4'), ('n', 'main', 0x0600F54C): ('imm', 'r11'),
    ('n', 'main', 0x0600F746): ('reg', 'r4'), ('n', 'main', 0x0600F74A): ('reg', 'r4'),
    ('n', 'main', 0x0600F74E): ('reg', 'r4'), ('n', 'main', 0x0600F752): ('reg', 'r4'),
    ('n', 'main', 0x0600F758): ('reg', 'r4'),
    # the USA disc: the same addresses (work/ntsc/mapaddr.py)
    ('u', 'main', 0x0600D964): ('imm', 'r4'), ('u', 'main', 0x0600F54C): ('imm', 'r11'),
    ('u', 'main', 0x0600F746): ('reg', 'r4'), ('u', 'main', 0x0600F74A): ('reg', 'r4'),
    ('u', 'main', 0x0600F74E): ('reg', 'r4'), ('u', 'main', 0x0600F752): ('reg', 'r4'),
    ('u', 'main', 0x0600F758): ('reg', 'r4'),
    # Christmas NiGHTS, USA disc: 4 bytes lower (work/ntsc/mapaddr.py --xmas)
    ('y', 'main', 0x0600E1EC): ('imm', 'r4'), ('y', 'main', 0x060100FC): ('imm', 'r11'),
    ('y', 'main', 0x060102F6): ('reg', 'r4'), ('y', 'main', 0x060102FA): ('reg', 'r4'),
    ('y', 'main', 0x060102FE): ('reg', 'r4'), ('y', 'main', 0x06010302): ('reg', 'r4'),
    ('y', 'main', 0x06010308): ('reg', 'r4'),
    ('x', 'main', 0x0600E1F0): ('imm', 'r4'), ('x', 'main', 0x06010100): ('imm', 'r11'),
    ('x', 'main', 0x060102FA): ('reg', 'r4'), ('x', 'main', 0x060102FE): ('reg', 'r4'),
    ('x', 'main', 0x06010302): ('reg', 'r4'), ('x', 'main', 0x06010306): ('reg', 'r4'),
    ('x', 'main', 0x0601030C): ('reg', 'r4'),
}
# t33 (test 29: the stars of NiGHTS' hands, the boost's trail and the models stopped at the 4:3 edges):
# the 3D's clip codes and the effects' point test. Each loads 176 into a register (mov #88 + shll),
# compares x with it (cmp/ge: right), adds it for the screen x and tests that (cmp/pz: left); only
# the two comparisons are widened, the register keeps 176 for the screen x. A: the models' vertices
# (the master's transforms), A2: the same on the slave (its jobs, NiGHTS' top view), B: the effects'
# points, C: the clip codes of another renderer. Offsets from the mov #88: A / A2 cmp/ge +4, cmp/pz
# +0x18; B +4 (r0), +0xA; C +4, +0xC. Found in each disc by its bytes (work/t32).
_WS_SITES = {
    'n': {'A': 0x0601F74A, 'A2': 0x0601FF76, 'B': 0x06020E9A, 'C': 0x0602130E},
    'u': {'A': 0x0601F752, 'A2': 0x0601FF7E, 'B': 0x06020EA2, 'C': 0x06021316},
    'x': {'A': 0x060238FE, 'A2': 0x0602412A, 'B': 0x060250AA, 'C': 0x0602551E},
    'y': {'A': 0x060238B6, 'A2': 0x060240E2, 'B': 0x06025062, 'C': 0x060254D6},
}
for _p, _s in _WS_SITES.items():
    for _k in ('A', 'A2'):
        WS_TUNE[(_p, 'main', _s[_k] + 4)] = ('reg', 'r12')
        WS_TUNE[(_p, 'main', _s[_k] + 0x18)] = ('reg', 'r10')
    WS_TUNE[(_p, 'main', _s['B'] + 4)] = ('reg', 'r0')
    WS_TUNE[(_p, 'main', _s['B'] + 0xA)] = ('reg', 'r10')
    WS_TUNE[(_p, 'main', _s['C'] + 4)] = ('reg', 'r12')
    WS_TUNE[(_p, 'main', _s['C'] + 0xC)] = ('reg', 'r10')
# t43 (test 40: the stars of NiGHTS' hands still stopped at the 4:3 edges): the particles' and the other
# point sprites' view cone: |x| <= z * 176/256, the ratio a literal (0x58000000, a multiply's upper half
# doubled), before the projection. It gets the margin (1/256 = 0x800000); it only decides what is drawn.
# Every load of that literal in the main programs (work/t43/find58.py); the demos: 29000 of these
# sprites and not one past the edges, where the effects of the sites above passed them
for _p, _as in (('n', (0x0602092C, 0x06020CBE, 0x06021188, 0x0603711E)),
                ('u', (0x06020934, 0x06020CC6, 0x06021190, 0x060370D2)),
                ('x', (0x06024B06, 0x06024EE2, 0x06025398, 0x06025C94, 0x0603C9C6)),
                ('y', (0x06024ABE, 0x06024E9A, 0x06025350, 0x06025C4C, 0x0603C95A))):
    for _a in _as:
        WS_TUNE[(_p, 'main', _a)] = ('ratio', 'r0')
# t34 (tests 27-30, Mystic Forest's top view: the 3D gone but NiGHTS): the job allocator (the slave's two
# model jobs A / B, flags at the slave GBR + 0x36; -1: both busy, the master transforms the model
# itself). The slave's polygons (the ground's, then the models it transforms) have 758 places
# (slave GBR + 74, counted down; the master's own 758 at + 72). On the Saturn the slave is busy with
# the ground, the allocator finds A / B busy and the master does most models with its places; here the
# slave runs at once and is always free, so every model went to the slave after the ground and found
# its places gone (widescreen: ~740 ground cells; 4:3: ~550, 59-80 places left). The flags read as
# "busy" once the slave has fewer than 192 places left (sh2_interp.c rt_slave_full).
for _p, _a in (('n', 0x06006096), ('u', 0x06006096), ('x', 0x060060EA), ('y', 0x060060E6)):
    WS_TUNE[(_p, 'main', _a)] = ('slavefull', 'r0')
# t37 (test 33, NiGHTS' Stick Canyon hung: an indirect SCU DMA through garbage at every vblank): the table
# of DMA transfers the games fill (060F0800 / 060F0C00, 0x400 bytes each, the length a word at GBR + 4 /
# + 6) has no bound where an entry is added; the length read there goes through sh2_interp.c
# rt_dmatab_len (at most 84 entries before the new one: the 85th place is used again). The reads of
# tables A / B in the adding function (NiGHTS 060045BC, Christmas NiGHTS 060046E0 / 060046DC).
for _p, _a in (('n', 0x060045D4), ('u', 0x060045D4), ('x', 0x060046F8), ('y', 0x060046F4)):
    WS_TUNE[(_p, 'main', _a)] = ('dmacap', '0')
    WS_TUNE[(_p, 'main', _a + 0x18)] = ('dmacap', '1')
# t40 (test 37, NiGHTS' last boss crashed at its start: the slave wrote to 1F6B4612): the VDP1 command
# inserts into the depth-sorted lists (master 0601F1EC / slave 0601F2A6 USA, 8 bytes lower PAL) take the
# bucket as depth >> 19 with no bound, into tables of 512 (060E8000 / 060E9000); a polygon 4096 or more
# away read a "list head" past the table (bucket 1038: other data) and wrote through it. The cause (t44):
# the game makes it depth >> 21 for that boss, by rewriting the two nops before the shifts (words_written
# above). The bound stays as a guard: a bucket past 511 takes the inserts' own way out (the polygon
# budget's), the command's place given back (r3 - 32), nothing linked (sh2_interp.c rt_sort_far counts them)
for _p, _a in (('n', 0x0601F210), ('n', 0x0601F2CA), ('u', 0x0601F218), ('u', 0x0601F2D2)):
    WS_TUNE[(_p, 'main', _a)] = ('sortcap', 'r14')
# t43 (asked for after test 40): START also skips the movies after the last boss. The movie program's test
# takes START only in the movies 0-3 (mov #4,r9: cmp/hs); now in all of them (0-10). The ending is in
# parts (4 or 6, then 5 or 7, then maybe 8), one press ends it all, and the program goes on to the
# credits by the number of the part it was in (5, 7 or 8): from 4 / 6 the number is moved to the next
# part as at a part's end (sh2_interp.c rt_movie_skip), or the credits were skipped too
for _p in ('n', 'u'):
    WS_TUNE[(_p, 'PRGMOVIE', 0x060B98DC)] = ('movies', 'r9')
    WS_TUNE[(_p, 'PRGMOVIE', 0x060B98E8)] = ('movieskip', 'r8')

# t44 (tests 37 and 41, Twin Seeds in widescreen): before the end the other child waits, still, just past the
# 4:3 picture's left edge (its place 060C2618 / 060C261C) until the third press of a button, when the camera
# turns to it and it flies in. In widescreen it waits 1024 higher, out of the picture, and is put back
# where the scene gives it its first move (060C2688). PRG7P is the same program in both discs
for _p in ('n', 'u'):
    WS_TUNE[(_p, 'PRG7P', 0x060C261A)] = ('waitup', 'r0')
    WS_TUNE[(_p, 'PRG7P', 0x060C2688)] = ('waitend', 'r3')

# t44 (test 41: "sounds sometimes missing, as if a limit stopped them"): the games give each effect one of 8
# channels, with a time and a priority, and drop it while the channel has another object's effect of the
# same or a higher priority (0600E98E: cmp/gt). Nothing changes; the drops are only counted, and the last
# ones go to the log with the sound commands (snd_saturn.cpp rt_snd_busy)
for _p, _a in (('n', 0x0600E98E), ('u', 0x0600E98E), ('x', 0x0600F34A), ('y', 0x0600F346)):
    WS_TUNE[(_p, 'main', _a)] = ('sndbusy', 'r10')

# t45: the code of the title screen (X, the Vita's triangle, seven times: smpc.c, rt_cheat). The stage's
# clock is the long at GBR+16, in fields. With the code on it stands still: the count of each field
# ('dec'), the one back while the game holds it ('inc'), the seconds a hit costs ('hit', and PRG3M's own)
# and the moving ground that takes what is left ('ground'). Nothing else lowers it, and nothing turns it
# into score.
# 'egg' (t48): the alarm clock that hunts the child on foot (Night Over when it gets there) is an object of
# every stage: 06034C4C makes it with 1200 fields to wait, 06034CD8 counts them, hidden at the player's
# place, and only then it shows itself. With the code on they are not counted: it stays in that first state
# and the child can walk about for as long as the player likes
# 'title' is the title screen's own task, waiting for START: it tells the runtime that the title is up and
# gives it the game's routine for effects (START's sound says that the code was taken)
for _p, _dec, _inc, _hit, _ground, _egg, _title, _fx in (
        ('n', 0x0602F562, 0x0603E312, 0x0601B28E, 0x06010E88, 0x06034D24, 0x0604593C, 0x0600E4C4),
        ('u', 0x0602F542, 0x0603E2C6, 0x0601B28E, 0x06010E88, 0x06034CD8, 0x060458E8, 0x0600E4C4),
        ('x', 0x06033BCC, 0x0604457E, 0x0601EFFA, 0x06011B18, 0x0603A57C, 0x0604D674, 0x0600EE04),
        ('y', 0x06033B60, 0x06044512, 0x0601EFF6, 0x06011B14, 0x0603A510, 0x0604D568, 0x0600EE00)):
    WS_TUNE[(_p, 'main', _dec)] = ('cheatkeep', 'r0 += 0xFFFFFFFFu;')
    WS_TUNE[(_p, 'main', _inc)] = ('cheatkeep', 'r0 += 0x00000001u;')
    WS_TUNE[(_p, 'main', _hit)] = ('cheatkeep', 'r0 -= r8;')
    WS_TUNE[(_p, 'main', _ground)] = ('cheatground', 'r0')
    WS_TUNE[(_p, 'main', _egg)] = ('cheatkeep', 'r0 += 0xFFFFFFFFu;')
    WS_TUNE[(_p, 'main', _title)] = ('title', '0x%08Xu' % _fx)
for _p in ('n', 'u'):
    WS_TUNE[(_p, 'PRG3M', 0x060C3476)] = ('cheatkeep', 'r0 -= r8;')
# and in Christmas NiGHTS every present is open: bits 1 to 24 of the player's record (+0x50) where the
# presents' screen and the select screen read them, the 25th box (its flag comes with a season of the year)
# and the seasons already seen (+0x94, five bits) of the select screen. Only what is read changes: the
# record, and so the save, stays as it is
for _p, _season in (('x', 0x060C6C16), ('y', 0x060C6BEE)):
    WS_TUNE[(_p, 'MEKURI', 0x060C1846)] = ('cheatbits', 'r12 0x01FFFFFEu')
    WS_TUNE[(_p, 'MEKURI', 0x060C1830)] = ('cheatbits', 'r0 1u')
    WS_TUNE[(_p, 'MEKURI', 0x060C190E)] = ('cheatbits', 'r0 1u')
    WS_TUNE[(_p, 'SEL', 0x060C4F4A)] = ('cheatbits', 'r3 0x01FFFFFEu')
    WS_TUNE[(_p, 'SEL', _season)] = ('cheatbits', 'r3 0x1Fu')


def ws_tune(prefix, mod, a, text):
    t = WS_TUNE.get((prefix, mod, a))
    if not t:
        return text
    kind, reg = t
    if kind == 'imm':
        new = text.replace('%s = 0x00000058u;' % reg, '%s = 0x00000058u + (uint32_t)(rt_ws_x + 1) / 2u;' % reg)
    elif kind == 'ratio':
        new = text.replace('%s = 0x58000000u;' % reg, '%s = 0x58000000u + (uint32_t)rt_ws_x * 0x800000u;' % reg)
    elif kind == 'sortcap':
        new = text.replace('r14 = r14 & 0xFFFF;',
                           'r14 = r14 & 0xFFFF; if (UNLIKELY(r14 >= 512u)) { extern unsigned rt_sort_far; rt_sort_far++; '
                           'r3 -= 32u; SAVE(); c->pc = c->pr; return; }')
    elif kind == 'waitup':
        new = text.replace('r0 = 0x0F700000u;', 'r0 = rt_ws_x ? 0x13700000u : 0x0F700000u;')
    elif kind == 'waitend':
        new = 'if (RD32(c, r3 + 52u) == 0x13700000u) WR32(c, r3 + 52u, 0x0F700000u); ' + text
    elif kind == 'sndbusy':
        new = text + (' if (!t) { extern void rt_snd_busy(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); '
                      'rt_snd_busy(r8, r4 << 16 | (r5 & 0xFFu) << 8 | (r6 & 0xFFu), r10, r0, RD16(c, r2)); }')
    elif kind == 'cheatkeep':
        new = text.replace(reg, '{ extern int rt_cheat; if (!rt_cheat) %s }' % reg)
    elif kind == 'cheatground':
        new = text.replace('r0 = 0x00000001u;', '{ extern int rt_cheat; r0 = rt_cheat ? RD32(c, c->gbr + 16) : 0x00000001u; }')
    elif kind == 'cheatbits':
        new = text + ' { extern int rt_cheat; if (rt_cheat) %s |= %s; }' % tuple(reg.split())
    elif kind == 'title':
        new = text + ' { extern void rt_title_tick(SH2 *, uint32_t); SAVE(); rt_title_tick(c, %s); }' % reg
    elif kind == 'movies':
        new = text.replace('r9 = 0x00000004u;', 'r9 = 0x0000000Bu;')
    elif kind == 'movieskip':
        new = text.replace('r8 = 0x060D9092u;', '{ extern void rt_movie_skip(SH2 *); rt_movie_skip(c); } r8 = 0x060D9092u;')
    elif kind == 'dmacap':
        new = text.replace('r0 = SX16(RD16(c, r0));',
                           '{ extern uint32_t rt_dmatab_len(SH2 *, uint32_t, int); r0 = rt_dmatab_len(c, SX16(RD16(c, r0)), %s); }' % reg)
    elif kind == 'slavefull':
        new = text.replace('r0 = SX16(RD16(c, r8));',
                           '{ extern int rt_slave_full(SH2 *); r0 = rt_slave_full(c) ? 0xFFFFFFFFu : SX16(RD16(c, r8)); }')
    else:
        new = re.sub(r'\b%s\b' % reg, '(%s + (uint32_t)rt_ws_x)' % reg, text)
    assert new != text, (prefix, mod, hex(a), text)
    return new


class Gen:
    def __init__(self, prog, entries, funcs, fn, patches=(frozenset(), {}), written=None):
        self.prog = prog
        self.entries = entries
        self.fn = fn
        self.mod = fn.mod
        self.labels = set()
        self.used = set()
        self.patched_bytes, self.patched_words = patches
        self.written = written or {}
        self.warned = WARNED

    def patched(self, a, n):
        if a == self.fn.entry and self.written.get((self.mod.name, a)) == 2 and \
                decode(self.mod.r16(a)).flow in ('bt', 'bf'):
            return True     # the rewritten bt / bf at an entry (generate)
        return any((self.mod.name, a + k) in self.patched_bytes for k in range(n))

    # -- registers ---------------------------------------------------------------------------
    def R(self, n):
        self.used.add(n)
        return 'r%d' % n

    # -- targets -----------------------------------------------------------------------------
    def direct(self, t):
        """C function to call for guest address t, or None (dispatcher)."""
        if t is None:
            return None
        if self.mod.valid(t) and t in self.entries[self.mod.name]:
            return fname(self.prog.prefix, self.mod, t)
        if self.prog.main.valid(t) and t in self.entries['main']:
            return fname(self.prog.prefix, self.prog.main, t)
        return None

    def goto(self, t, src):
        """Branch to t: inside the function, or tail call."""
        if t in self.fn.body and t != self.fn.entry or (t == self.fn.entry and t in self.fn.body):
            self.labels.add(t)
            if t <= src:
                idle = self.idle_loop(t, src)
                if idle:
                    k, reads = idle
                    IDLE_LOOPS.append((self.mod.name, t))
                    ok = ' && '.join('IDLE_READ_OK(%s)' % r for r in reads) or '1'
                    return 'IDLE_SKIP(%d, %s); POLL(0x%08Xu); goto L_%08X;' % (k, ok, t, t)
                return 'POLL(0x%08Xu); goto L_%08X;' % (t, t)
            return 'goto L_%08X;' % t
        return self.tail(t)

    # -- idle loops ----------------------------------------------------------------------------
    def pure(self, a, ins):
        """(registers read, registers written, address read or None) of an instruction an idle loop
        may hold (no store, no call, no system register; 'T' the T bit, 'G' GBR), or None. The
        address is a C expression of the registers it is made of (the set third)."""
        n, m, f, mn, imm = ins.n, ins.m, ins.fmt, ins.mn, ins.imm
        R = lambda x: self.R(x)
        if ins.illegal or self.patched(a, 2):
            return None
        if f == 'z':
            return ((), ('T',), None) if mn in ('clrt', 'sett') else (((), (), None) if mn == 'nop' else None)
        if f == 'n':
            if mn in ('cmp/pz', 'cmp/pl'):
                return ((n,), ('T',), None)
            if mn == 'dt':
                return ((n,), (n, 'T'), None)
            if mn == 'movt':
                return (('T',), (n,), None)
            if mn in ('shll', 'shal', 'shlr', 'shar', 'rotl', 'rotr'):
                return ((n,), (n, 'T'), None)
            if mn in ('rotcl', 'rotcr'):
                return ((n, 'T'), (n, 'T'), None)
            if mn in ('shll2', 'shll8', 'shll16', 'shlr2', 'shlr8', 'shlr16'):
                return ((n,), (n,), None)
            return None
        if f == 'nm':
            if mn in ('mov.b ld', 'mov.w ld', 'mov.l ld'):
                return ((m,), (n,), (R(m), (m,)))
            if mn in ('mov', 'not', 'neg', 'extu.b', 'extu.w', 'exts.b', 'exts.w', 'swap.b', 'swap.w'):
                return ((m,), (n,), None)
            if mn in ('add', 'sub', 'and', 'or', 'xor', 'xtrct'):
                return ((n, m), (n,), None)
            if mn in ('cmp/eq', 'cmp/hs', 'cmp/hi', 'cmp/ge', 'cmp/gt', 'tst', 'cmp/str'):
                return ((n, m), ('T',), None)
            return None
        if f == 'ld_r0':
            return ((0, m), (n,), ('%s + %s' % (R(0), R(m)), (0, m)))
        if f == 'ld_disp':
            return ((m,), (n,), ('%s + %d' % (R(m), imm), (m,)))
        if f == 'ld_r0_disp':
            return ((m,), (0,), ('%s + %d' % (R(m), imm), (m,)))
        if f == 'ld_gbr':
            return (('G',), (0,), ('c->gbr + %d' % imm, ('G',)))
        if f == 'imm_n':
            return ((), (n,), None) if mn == 'mov' else ((n,), (n,), None)
        if f == 'imm_r0':
            return ((0,), ('T',), None) if mn in ('cmp/eq', 'tst') else ((0,), (0,), None)
        if f == 'imm_gbr':
            return ((0, 'G'), ('T',), ('c->gbr + %s' % R(0), (0, 'G'))) if mn == 'tst.b' else None
        if f == 'pcrel':
            t = branch_target(ins, a)
            if self.patched(t, 4 if mn == 'mov.l' else 2):
                return ((), (n,), ('0x%08Xu' % t, ()))
            return ((), (n,), None)
        if f == 'mova':
            return ((), (0,), None)
        return None

    def entry_points(self):
        """Every address of the function that execution can reach other than by falling through or
        by stepping in a straight line: the entry, the targets of its branches and jumps (tables
        included) and its resume points (the return address of each call, mova targets). Worked
        out once from the whole body (self.labels only grows while the code is emitted)."""
        if getattr(self, '_entry_points', None) is not None:
            return self._entry_points
        fn = self.fn
        pts = {fn.entry}
        for a, ins in fn.body.items():
            fl = ins.flow
            if fl in ('bt', 'bf', 'bts', 'bfs', 'bra'):
                pts.add(branch_target(ins, a))
            elif fl in ('bsr', 'jsr', 'bsrf'):
                pts.add(a + 4)
            elif fl in ('jmp', 'braf'):
                j = fn.jumps.get(a)
                if j is not None and j[0] == 'inner':
                    pts.add(j[1])
                elif j is not None and j[0] == 'table':
                    pts.update(j[1])
            if ins.fmt == 'mova':
                pts.add(branch_target(ins, a))
        for a in fn.slots:
            ins = self.mod.insn(a)
            if ins.fmt == 'mova':
                pts.add(branch_target(ins, a))
        self._entry_points = frozenset(t for t in pts if t in fn.body)
        return self._entry_points

    def idle_loop(self, top, br):
        """A loop from top to the backward branch at br that every pass computes the same: only
        loads, register operations, tests and branches out of it, no register (or T) carried from
        one pass to the next (read before it is written and written too), the addresses it reads
        made of registers not written after the load, and no way into it but at top (a branch,
        jump, resume point or the entry inside it would start a pass part of the way through,
        whose registers IDLE_SKIP must not take for a whole pass's). Then (cycles per pass, the
        addresses as C expressions at the branch), else None. gen.h's IDLE_SKIP skips the passes."""
        body, mod = self.fn.body, self.mod
        end = br + (4 if body.get(br) is not None and body[br].delay else 2)
        if any(top < p < end for p in self.entry_points()):
            return None
        seq = []                                   # (reads, writes, address) in execution order
        k = 0
        a = top
        while True:
            ins = body.get(a)
            if ins is None or a > br:
                return None
            k += 2 if ins.delay else 1
            if a == br:
                if branch_target(ins, a) != top or ins.flow not in ('bt', 'bf', 'bts', 'bfs', 'bra'):
                    return None
                if ins.flow != 'bra':
                    seq.append((('T',), (), None))
                if ins.delay:
                    p = self.pure(a + 2, mod.insn(a + 2))
                    if p is None:
                        return None
                    seq.append(p)
                break
            if ins.flow is not None:
                t = branch_target(ins, a)
                if ins.flow not in ('bt', 'bf', 'bts', 'bfs') or top <= t <= br:
                    return None
                seq.append((('T',), (), None))
                if ins.delay:
                    p = self.pure(a + 2, mod.insn(a + 2))
                    if p is None:
                        return None
                    seq.append(p)
                    a += 4
                else:
                    a += 2
                continue
            p = self.pure(a, ins)
            if p is None:
                return None
            seq.append(p)
            a += 2
        written, live_in = set(), set()
        for rd, wr, _ in seq:
            live_in.update(r for r in rd if r not in written)
            written.update(wr)
        if live_in & written:
            return None
        reads = []
        for i, (_, _, ad) in enumerate(seq):
            if ad is None:
                continue
            expr, regs = ad
            if any(r in wr for _, wr, _ in seq[i:] for r in regs):
                return None
            reads.append(expr)
        return k, reads

    def tail(self, t):
        d = self.direct(t)
        if d:
            return 'SAVE(); DTAIL(%s, 0x%08Xu); return;' % (d, t)
        return 'SAVE(); rt_dispatch(c, 0x%08Xu); return;' % t

    # -- one instruction (not a branch) -------------------------------------------------------
    def insn(self, a, ins):
        n, m, imm, f, mn = ins.n, ins.m, ins.imm, ins.fmt, ins.mn
        Rn = lambda: self.R(n)
        Rm = lambda: self.R(m)
        R0 = lambda: self.R(0)
        sz = {'mov.b': 8, 'mov.w': 16, 'mov.l': 32}
        ld = lambda bits, addr: ('SX8(RD8(c, %s))' % addr if bits == 8 else
                                 'SX16(RD16(c, %s))' % addr if bits == 16 else 'RD32(c, %s)' % addr)
        if f == 'z':
            return {'nop': '', 'clrt': 't = 0;', 'sett': 't = 1;', 'clrmac': 'c->mach = c->macl = 0;',
                    'div0u': 'OP_DIV0U(c, t);'}[mn]
        if f in ('sr', 'gbr', 'vbr') and mn == 'stc':
            return '%s = %s;' % (Rn(), 'SR_GET()' if f == 'sr' else 'c->' + f)
        if f in ('mach', 'macl', 'pr'):
            return '%s = c->%s;' % (Rn(), f)
        if f == 'n':
            r = Rn()
            simple = {
                'movt': '%s = t;' % r, 'dt': '%s -= 1; t = %s == 0;' % (r, r),
                'cmp/pz': 't = (int32_t)%s >= 0;' % r, 'cmp/pl': 't = (int32_t)%s > 0;' % r,
                'tas.b': 'OP_TAS(c, %s, t);' % r,
                'shll': 'OP_SHLL(%s, t);' % r, 'shal': 'OP_SHLL(%s, t);' % r, 'shlr': 'OP_SHLR(%s, t);' % r,
                'shar': 'OP_SHAR(%s, t);' % r, 'rotl': 'OP_ROTL(%s, t);' % r, 'rotr': 'OP_ROTR(%s, t);' % r,
                'rotcl': 'OP_ROTCL(%s, t);' % r, 'rotcr': 'OP_ROTCR(%s, t);' % r,
                'shll2': '%s <<= 2;' % r, 'shll8': '%s <<= 8;' % r, 'shll16': '%s <<= 16;' % r,
                'shlr2': '%s >>= 2;' % r, 'shlr8': '%s >>= 8;' % r, 'shlr16': '%s >>= 16;' % r,
                'sts.l mach': '%s -= 4; WR32(c, %s, c->mach);' % (r, r),
                'sts.l macl': '%s -= 4; WR32(c, %s, c->macl);' % (r, r),
                'sts.l pr': '%s -= 4; WR32(c, %s, c->pr);' % (r, r),
                'stc.l gbr': '%s -= 4; WR32(c, %s, c->gbr);' % (r, r),
                'stc.l vbr': '%s -= 4; WR32(c, %s, c->vbr);' % (r, r),
                'stc.l sr': '{ uint32_t _v = SR_GET(); %s -= 4; WR32(c, %s, _v); }' % (r, r),
                'lds.l mach': 'c->mach = RD32(c, %s); %s += 4;' % (r, r),
                'lds.l macl': 'c->macl = RD32(c, %s); %s += 4;' % (r, r),
                'lds.l pr': 'c->pr = RD32(c, %s); %s += 4;' % (r, r),
                'ldc.l gbr': 'c->gbr = RD32(c, %s); %s += 4;' % (r, r),
                'ldc.l vbr': 'c->vbr = RD32(c, %s); %s += 4;' % (r, r),
                'lds mach': 'c->mach = %s;' % r, 'lds macl': 'c->macl = %s;' % r, 'lds pr': 'c->pr = %s;' % r,
                'ldc gbr': 'c->gbr = %s;' % r, 'ldc vbr': 'c->vbr = %s;' % r,
                'ldc sr': 'sh2_set_sr(c, %s); t = c->t;' % r,
                'ldc.l sr': '{ uint32_t _v = RD32(c, %s); %s += 4; sh2_set_sr(c, _v); t = c->t; }' % (r, r),
            }
            return simple[mn]
        if f == 'nm':
            rn, rm = Rn(), Rm()
            base = mn.split(' ')[0]
            if mn.endswith(' st'):
                return 'WR%d(c, %s, %s);' % (sz[base], rn, rm)
            if mn.endswith(' push'):
                b = sz[base] // 8
                return '{ uint32_t _v = %s, _a = %s - %d; WR%d(c, _a, _v); %s = _a; }' % (rm, rn, b, sz[base], rn)
            if mn.endswith(' ld'):
                return '%s = %s;' % (rn, ld(sz[base], rm))
            if mn.endswith(' pop'):
                b = sz[base] // 8
                if n == m:
                    return '%s = %s;' % (rn, ld(sz[base], rm))
                return '{ uint32_t _v = %s; %s += %d; %s = _v; }' % (ld(sz[base], rm), rm, b, rn)
            ops = {
                'mov': '%s = %s;', 'add': '%s += %s;', 'sub': '%s -= %s;', 'and': '%s &= %s;',
                'or': '%s |= %s;', 'xor': '%s ^= %s;', 'not': '%s = ~%s;', 'neg': '%s = 0u - %s;',
                'extu.b': '%s = %s & 0xFF;', 'extu.w': '%s = %s & 0xFFFF;',
                'exts.b': '%s = SX8(%s);', 'exts.w': '%s = SX16(%s);',
                'swap.b': 'OP_SWAPB(%s, %s);', 'swap.w': 'OP_SWAPW(%s, %s);', 'xtrct': 'OP_XTRCT(%s, %s);',
            }
            if mn in ops:
                return ops[mn] % (rn, rm)
            tops = {
                'addc': 'OP_ADDC(%s, %s, t);', 'addv': 'OP_ADDV(%s, %s, t);', 'subc': 'OP_SUBC(%s, %s, t);',
                'subv': 'OP_SUBV(%s, %s, t);', 'negc': 'OP_NEGC(%s, %s, t);', 'cmp/str': 'OP_CMPSTR(%s, %s, t);',
            }
            if mn in tops:
                return tops[mn] % (rn, rm)
            cmp = {
                'cmp/eq': 't = %s == %s;', 'cmp/hs': 't = %s >= %s;', 'cmp/hi': 't = %s > %s;',
                'cmp/ge': 't = (int32_t)%s >= (int32_t)%s;', 'cmp/gt': 't = (int32_t)%s > (int32_t)%s;',
                'tst': 't = (%s & %s) == 0;',
            }
            if mn in cmp:
                return cmp[mn] % (rn, rm)
            if mn == 'div0s':
                return 'OP_DIV0S(c, %s, %s, t);' % (rn, rm)
            if mn == 'div1':
                return 'sh2_div1(c, &%s, &%s, &t);' % (rn, rm)
            if mn == 'mul.l':
                return 'c->macl = %s * %s;' % (rn, rm)
            if mn == 'mulu.w':
                return 'c->macl = (%s & 0xFFFF) * (%s & 0xFFFF);' % (rn, rm)
            if mn == 'muls.w':
                return 'c->macl = (uint32_t)((int32_t)(int16_t)%s * (int32_t)(int16_t)%s);' % (rn, rm)
            if mn == 'dmuls.l':
                return 'OP_DMULS(c, %s, %s);' % (rn, rm)
            if mn == 'dmulu.l':
                return 'OP_DMULU(c, %s, %s);' % (rn, rm)
            if mn == 'mac.w':
                return 'sh2_macw(c, &%s, &%s);' % (rn, rm)
            if mn == 'mac.l':
                return 'sh2_macl(c, &%s, &%s);' % (rn, rm)
        if f == 'st_r0':
            return 'WR%d(c, %s + %s, %s);' % (sz[mn], R0(), Rn(), Rm())
        if f == 'ld_r0':
            return '%s = %s;' % (Rn(), ld(sz[mn], '%s + %s' % (R0(), Rm())))
        if f == 'st_disp':
            return 'WR32(c, %s + %d, %s);' % (Rn(), imm, Rm())
        if f == 'ld_disp':
            return '%s = RD32(c, %s + %d);' % (Rn(), Rm(), imm)
        if f == 'imm_n':
            if mn == 'mov':
                return '%s = 0x%08Xu;' % (Rn(), imm & 0xFFFFFFFF)
            return '%s += 0x%08Xu;' % (Rn(), imm & 0xFFFFFFFF)
        if f == 'st_r0_disp':
            return 'WR%d(c, %s + %d, %s);' % (sz[mn], Rm(), imm, R0())
        if f == 'ld_r0_disp':
            return '%s = %s;' % (R0(), ld(sz[mn], '%s + %d' % (Rm(), imm)))
        if f == 'imm_r0':
            r0 = R0()
            if mn == 'cmp/eq':
                return 't = %s == 0x%08Xu;' % (r0, imm & 0xFFFFFFFF)
            if mn == 'tst':
                return 't = (%s & 0x%02X) == 0;' % (r0, imm)
            return '%s %s= 0x%02X;' % (r0, {'and': '&', 'or': '|', 'xor': '^'}[mn], imm)
        if f == 'imm_gbr':
            r0 = R0()
            if mn == 'tst.b':
                return 't = (RD8(c, c->gbr + %s) & 0x%02X) == 0;' % (r0, imm)
            op = {'and.b': '&', 'or.b': '|', 'xor.b': '^'}[mn]
            return '{ uint32_t _a = c->gbr + %s; WR8(c, _a, RD8(c, _a) %s 0x%02X); }' % (r0, op, imm)
        if f == 'pcrel':
            t = branch_target(ins, a)
            if self.patched(t, 4 if mn == 'mov.l' else 2):     # rewritten at run time: not folded
                return '%s = %s;' % (Rn(), ld(32 if mn == 'mov.l' else 16, '0x%08Xu' % t))
            if mn == 'mov.l':
                v = self.mod.r32(t)
            else:
                v = (self.mod.r16(t) ^ 0x8000) - 0x8000
            return '%s = 0x%08Xu;' % (Rn(), v & 0xFFFFFFFF)
        if f == 'mova':
            return '%s = 0x%08Xu;' % (R0(), branch_target(ins, a))
        if f == 'st_gbr':
            return 'WR%d(c, c->gbr + %d, %s);' % (sz[mn], imm, R0())
        if f == 'ld_gbr':
            return '%s = %s;' % (R0(), ld(sz[mn], 'c->gbr + %d' % imm))
        raise ValueError('no translation for %s at %08X' % (ins.text(a), a))

    def insn_at(self, a, ins):
        """insn(); for an instruction the game rewrites, a switch on the word in memory: the image's
        word and each listed variant that is a plain instruction get their translation, anything
        else goes through the interpreter (one instruction; a branch there is an error)."""
        if not self.patched(a, 2):
            return ws_tune(self.prog.prefix, self.mod.name, a, self.insn(a, ins))
        cases = []
        image = self.mod.r16(a)
        for w in self.branch_variants(a):
            v = decode(w)
            if not v.illegal and v.flow in ('bt', 'bf'):     # a variant that branches (06010396 above)
                c = self.patched_case(a, w)
                if c:
                    cases.append(c)
                continue
            if v.illegal or v.flow is not None or v.mn in ('ldc', 'ldc.l') or v.mn.startswith(('ldc sr', 'ldc.l sr')):
                continue
            try:
                cases.append('case 0x%04X: %s break;' % (w, self.insn(a, v)))
            except ValueError:
                continue
        # anything else: that one instruction in the interpreter, or (a branch) the rest of the function
        return ('switch (RD16(c, 0x%08Xu)) { %s default: SAVE(); c->pc = 0x%08Xu; '
                'if (sh2_interp_step(c) == 1) { c->pc = 0x%08Xu; sh2_interp_function(c, 1); return; } LOAD(); break; }'
                % (a, ' '.join(cases), a, a))

    def branch_variants(self, a):
        """The words the game may leave at a rewritten site: the image's, the patch tables', and for every
        bt / bf among them the other condition with the same displacement (Christmas NiGHTS also turns
        the bt at 06010394 into a bf, 8B24, in Elliot's dream: not through a patch table; that one ran the
        rest of the ground's function in the interpreter, test 12: Christmas at ~17 fps)."""
        image = self.mod.r16(a)
        ws = [image] + sorted(self.patched_words.get((self.mod.name, a), set()) - {image})
        for w in list(ws):
            if (w & 0xFD00) == 0x8900 and (w ^ 0x0200) not in ws:     # bt 89xx <-> bf 8Bxx
                ws.append(w ^ 0x0200)
        return ws

    def patched_case(self, a, w):
        """The case of a switch on the word at a for the variant w: a plain instruction, or a bt / bf to
        an address of this function (taken by goto, else not at all), None for anything else."""
        v = decode(w)
        if v.illegal:
            return None
        if v.flow in ('bt', 'bf'):
            t = branch_target(v, a)
            if t not in self.fn.body:
                return None
            return 'case 0x%04X: if (%s) { %s } break;' % (w, 't' if v.flow == 'bt' else '!t', self.goto(t, a))
        if v.flow is not None or v.mn in ('ldc', 'ldc.l') or v.mn.startswith(('ldc sr', 'ldc.l sr')):
            return None
        try:
            return 'case 0x%04X: %s break;' % (w, self.insn(a, v))
        except ValueError:
            return None

    # -- whole function ----------------------------------------------------------------------
    def generate(self):
        fn = self.fn
        addrs = sorted(fn.body)
        code = {}       # addr -> list of C lines
        nexts = {}      # addr -> fall-through address or None
        for a in addrs:
            ins = fn.body[a]
            lines, nxt = self.flow(a, ins)
            code[a] = lines
            nexts[a] = nxt
        out = []
        name = fname(self.prog.prefix, self.mod, fn.entry)
        used = sorted(self.used)
        out.append('void %s(SH2 *c)' % name)
        out.append('{')
        out.append('    ENTER(0x%08Xu);' % fn.entry)
        if used:
            out.append('    uint32_t %s;' % ', '.join('r%d = c->r[%d]' % (r, r) for r in used))
        out.append('    uint32_t t = c->t;')
        save = ' '.join('c->r[%d] = r%d;' % (r, r) for r in used) + ' c->t = t;'
        load = ' '.join('r%d = c->r[%d];' % (r, r) for r in used) + ' t = c->t;'
        out.append('#define SAVE() do { %s } while (0)' % save)
        out.append('#define LOAD() do { %s } while (0)' % load)
        # resume points: the return address of every call and every mova target in the body
        res = set()
        for a in addrs:
            ins = fn.body[a]
            if ins.flow in ('bsr', 'jsr', 'bsrf') and a + 4 in fn.body:
                res.add(a + 4)
            if ins.fmt == 'mova':
                t = branch_target(ins, a)
                if t in fn.body and t != fn.entry:
                    res.add(t)
        for a in fn.slots:
            ins = self.mod.insn(a)
            if ins.fmt == 'mova':
                t = branch_target(ins, a)
                if t in fn.body and t != fn.entry:
                    res.add(t)
        self.resumes = sorted(res)
        if self.resumes:
            self.labels.update(self.resumes)
            out.append('    if (UNLIKELY(c->resume)) {')
            out.append('        uint32_t _r = c->resume; c->resume = 0;')
            out.append('        switch (_r) { %s default: break; }' % ' '.join(
                'case 0x%08Xu: goto L_%08X;' % (r, r) for r in self.resumes))
            out.append('    }')
        n = self.written.get((self.mod.name, fn.entry))
        if n == 2 and decode(self.mod.r16(fn.entry)).flow in ('bt', 'bf'):
            # a bt / bf the game turns into the other (the face test of the model renderers; in
            # Christmas NiGHTS's Elliot's dream 0602421A stays the other way: test 12, the whole
            # function in the interpreter at every call): its flow() is a switch over both (and the
            # interpreter for anything else), instead of the check below
            n = None
        if n:       # entry overwritten by the game (entries_written): run it as it is in memory
            img = self.mod.r32(fn.entry) if n == 4 else self.mod.r16(fn.entry)
            out.append('    if (UNLIKELY(RD%d(c, 0x%08Xu) != 0x%0*Xu)) { c->pc = 0x%08Xu; sh2_interp_function(c, 1); return; }'
                       % (n * 8, fn.entry, n * 2, img, fn.entry))
        if addrs[0] != fn.entry:
            self.labels.add(fn.entry)
            out.append('    goto L_%08X;' % fn.entry)
        pending = 0
        for i, a in enumerate(addrs):
            ins = fn.body[a]
            if a in self.labels:
                if pending:
                    out.append('    c->cycles -= %d;' % pending)
                    pending = 0
                out.append('L_%08X:' % a)
            pending += 2 if ins.delay else 1
            if ins.flow is not None or ins.mn in ('ldc', 'ldc.l') or ins.mn.startswith(('ldc sr', 'ldc.l sr')):
                if pending:
                    out.append('    c->cycles -= %d;' % pending)
                    pending = 0
            out.append('    /* %08X  %s */' % (a, ins.text(a)))
            for s in code[a]:
                if s:
                    out.append('    ' + s)
            nxt = nexts[a]
            if nxt is not None:
                following = addrs[i + 1] if i + 1 < len(addrs) else None
                if following != nxt:
                    if pending:
                        out.append('    c->cycles -= %d;' % pending)
                        pending = 0
                    out.append('    ' + self.goto(nxt, a))
        out.append('#undef SAVE')
        out.append('#undef LOAD')
        out.append('}')
        # labels referenced by the gotos emitted after the walk above
        missing = [l for l in self.labels if l not in fn.body]
        assert not missing, missing
        text = '\n'.join(out)
        return name, text

    def flow(self, a, ins):
        """C lines for the instruction at a, and its fall-through address (None if it never falls through)."""
        fl = ins.flow
        fn = self.fn
        if fl is None:
            s = self.insn_at(a, ins)
            if ins.mn in ('ldc', 'ldc.l') and ins.fmt == 'n' or ins.mn in ('ldc sr', 'ldc.l sr'):
                s += ' POLL(0x%08Xu);' % (a + 2)
            return [s], a + 2
        if self.patched(a, 2) and fl in ('bt', 'bf'):
            # a conditional branch the game rewrites (Christmas NiGHTS's ground, 06010394: "bt" or "nop"
            # by its patch table at 06011C00; Elliot's dream uses the "nop" form): a switch on the word in
            # memory, the image's branch, a nop or another bt / bf within the function; anything else
            # runs the rest of the function in the interpreter
            cases = []
            for w in self.branch_variants(a):
                c = self.patched_case(a, w)
                if c:
                    cases.append(c)
            return ['switch (RD16(c, 0x%08Xu)) { %s default: SAVE(); c->pc = 0x%08Xu; sh2_interp_function(c, 1); return; }'
                    % (a, ' '.join(cases), a)], a + 2
        if self.patched(a, 2) and (self.mod.name, a) not in self.warned:
            self.warned.add((self.mod.name, a))
            print('warning: %s %08X: the game rewrites this branch at run time (not handled)' % (self.mod.name, a))
        if fl == 'trapa':
            return ['SAVE(); c->pc = 0x%08Xu; rt_trapa(c, %d); LOAD(); CHECK_RET(0x%08Xu);' % (a + 2, ins.imm, a + 2)], a + 2
        if fl == 'sleep':
            return ['SAVE(); c->pc = 0x%08Xu; rt_sleep(c); LOAD(); CHECK_RET(0x%08Xu);' % (a + 2, a + 2)], a + 2
        if fl in ('bt', 'bf'):
            t = branch_target(ins, a)
            cond = 't' if fl == 'bt' else '!t'
            return ['if (%s) { %s }' % (cond, self.goto(t, a))], a + 2
        slot_ins = fn.mod.insn(a + 2)
        slot = self.insn_at(a + 2, slot_ins)
        if fl in ('bts', 'bfs'):
            t = branch_target(ins, a)
            cond = '_c' if fl == 'bts' else '!_c'
            return ['{ uint32_t _c = t; %s if (%s) { %s } }' % (slot, cond, self.goto(t, a))], a + 4
        if fl == 'rts':
            return ['{ uint32_t _t = c->pr; %s SAVE(); c->pc = _t; return; }' % slot], None
        if fl == 'rte':
            r15 = self.R(15)
            return ['{ uint32_t _pc = RD32(c, %s); %s += 4; uint32_t _sr = RD32(c, %s); %s += 4; '
                    'sh2_set_sr(c, _sr); t = c->t; %s SAVE(); c->pc = _pc; return; }' % (r15, r15, r15, r15, slot)], None
        if fl == 'bra':
            t = branch_target(ins, a)
            return ['{ %s %s }' % (slot, self.goto(t, a))], None
        if fl in ('bsr', 'jsr', 'bsrf'):
            ret = a + 4
            t = fn.calls.get(a)
            if fl == 'bsr':
                t = branch_target(ins, a)
                tgt = '0x%08Xu' % t
            elif fl == 'jsr':
                tgt = self.R(ins.n)
            else:
                tgt = '0x%08Xu + %s' % (a + 4, self.R(ins.n))
            d = self.direct(t)
            call = 'DCALL(%s, 0x%08Xu);' % (d, t) if d else 'rt_dispatch(c, _t);'
            # t39 (tests 33-35, NiGHTS' Stick Canyon, the magnet machine: "jsr @r0 / lds.l @r15+,pr" at
            # PRG6P 060BD838): a delay slot that writes PR keeps its value (the SH-2 writes the slot's
            # PR after the branch's: the call is a tail call, the callee returns to the caller's caller);
            # one that reads PR reads the old one (the slot runs first: "bsr / sts.l pr,@-r15" prologues).
            # Until t38 the return address overwrote the slot's PR: 0600D1A0 returned into 060BD83C, which
            # ran with garbage registers, its vertex count 060D1500, and wrote over the whole work RAM
            if slot.lstrip().startswith('c->pr = '):
                return ['{ uint32_t _t = %s; (void)_t; %s SAVE(); %s LOAD(); CHECK_RET(0x%08Xu); }'
                        % (tgt, slot, call, ret)], ret
            return ['{ uint32_t _t = %s; (void)_t; %s SAVE(); c->pr = 0x%08Xu; %s LOAD(); CHECK_RET(0x%08Xu); }'
                    % (tgt, slot, ret, call, ret)], ret
        if fl in ('jmp', 'braf'):
            tgt = self.R(ins.n) if fl == 'jmp' else '0x%08Xu + %s' % (a + 4, self.R(ins.n))
            j = fn.jumps.get(a)
            if j is None:
                raise ValueError('unresolved jump at %08X' % a)
            if j[0] == 'inner':
                return ['{ %s %s }' % (slot, self.goto(j[1], a))], None
            if j[0] == 'tail':
                return ['{ %s %s }' % (slot, self.tail(j[1]))], None
            if j[0] == 'table':
                return ['{ uint32_t _t = %s; %s switch (_t) { %s default: SAVE(); rt_dispatch(c, _t); return; } }'
                        % (tgt, slot, self.cases(sorted(set(j[1])), a))], None
            return ['{ uint32_t _t = %s; %s SAVE(); rt_dispatch(c, _t); return; }' % (tgt, slot)], None
        raise ValueError(fl)

    def cases(self, targets, src):
        out = []
        for t in targets:
            if t in self.fn.body:
                out.append('case 0x%08Xu: %s' % (t, self.goto(t, src)))
            else:
                d = self.direct(t)
                if d:
                    out.append('case 0x%08Xu: SAVE(); DTAIL(%s, 0x%08Xu); return;' % (t, d, t))
        return ' '.join(out)


def overlay_checks(prog, m, e, f):
    """rt.c tells which overlay is loaded by the 8 bytes at a function's address. Where another overlay
    loaded at the same address has the same 8 bytes there but differs in an instruction of f or a literal
    it reads (Christmas NiGHTS's PRG1M / PRG1MX: 8 functions, NiGHTS's PRG3P / PRG6P: their entry), the
    (address, word) pairs that tell them apart, one per such overlay; [] for every other function."""
    if f is None or m is prog.main:
        return []
    used = set()
    for a, ins in f.body.items():
        used.update((a, a + 1))
        if ins.fmt == 'pcrel':
            t = branch_target(ins, a)
            used.update(range(t, t + (4 if ins.mn == 'mov.l' else 2)))
    out = []
    for o in prog.modules:
        if o is m or o is prog.main or o.base != m.base:
            continue
        if o.r32(e) != m.r32(e) or o.r32(e + 4) != m.r32(e + 4):
            continue
        for x in sorted(used):
            w = x & ~3
            if m.r32(w) is not None and o.r32(w) != m.r32(w):
                if (w, m.r32(w)) not in out:
                    out.append((w, m.r32(w)))
                break
    return out


def main():
    game, files_dir, prs_dir, out_dir = sys.argv[1:5]
    prog = analyze.Program(game, files_dir, prs_dir)
    entries = analyze.discover(prog)
    funcs = analyze.build(prog, entries)
    patches = load_patches(prog)
    print('rewritten at run time (patch tables): %d bytes' % len(patches[0]))
    taken = literals_taken(prog, funcs)
    print('literals kept as variables (address taken): %d bytes' % len(taken - patches[0]))
    patches = (patches[0] | taken, patches[1])
    words = words_written(prog, funcs)
    print('instructions rewritten one by one: %s' % (', '.join('%s %08X {%s}' % (m, a, ' '.join('%04X' % w for w in sorted(v)))
                                                               for (m, a), v in sorted(words.items())) or 'none'))
    for (m, a), v in words.items():
        patches[1].setdefault((m, a), set()).update(v)
    patches = (patches[0] | {(m, a + k) for m, a in words for k in (0, 1)}, patches[1])
    written = entries_written(prog, funcs)
    print('function entries the game overwrites (checked on entry): %d' % len(written))
    os.makedirs(out_dir, exist_ok=True)
    p = prog.prefix
    protos = []
    sources = []
    tables = []
    fobj = {}       # C name -> analysed function (for the overlay checks below)
    for m in prog.modules:
        mf = [(e, funcs[(m.name, e)]) for e in sorted(entries[m.name])]
        mf = [(e, f) for e, f in mf if not f.bad and f.body]
        names = []
        chunk = []
        idx = 0

        def flush():
            nonlocal chunk, idx
            if not chunk:
                return
            path = '%s_%s_%02d.c' % (p, m.name, idx)
            with open(os.path.join(out_dir, path), 'w') as fo:
                fo.write('/* Generated by tools/recomp.py from %s (%s) - do not edit, do not share */\n' % (m.name, game))
                fo.write('#include "gen.h"\n#include "funcs.h"\n\n')
                fo.write('\n\n'.join(chunk))
                fo.write('\n')
            sources.append(path)
            chunk = []
            idx += 1

        resume_rows = []
        for e, f in mf:
            g = Gen(prog, entries, funcs, f, patches, written)
            name, text = g.generate()
            names.append((e, name))
            fobj[name] = f
            for r in g.resumes:
                resume_rows.append((r, name))
            protos.append('void %s(SH2 *c);' % name)
            chunk.append(text)
            if len(chunk) >= FUNCS_PER_FILE:
                flush()
        flush()
        tables.append((m, names, resume_rows))

    with open(os.path.join(out_dir, 'funcs.h'), 'w') as fo:
        fo.write('/* Generated by tools/recomp.py - do not edit */\n#pragma once\n#include "sh2.h"\n\n')
        fo.write('\n'.join(protos) + '\n')
    with open(os.path.join(out_dir, '%s_modules.c' % p), 'w') as fo:
        fo.write('/* Generated by tools/recomp.py - do not edit */\n#include "funcs.h"\n#include "modules.h"\n\n')
        counts = []
        for m, names, resume_rows in tables:
            rows = [(e, name, 0) for e, name in names]
            have = set(e for e, _ in names)
            seen = set()
            for r, name in resume_rows:
                if r not in have and r not in seen:
                    rows.append((r, name, 1))
                    seen.add(r)
            rows.sort()
            chk_names = {}
            for e, name, res in rows:
                chk = overlay_checks(prog, m, e, fobj.get(name))
                if chk:
                    cn = '%s_%s_chk_%08X' % (p, m.name, e)
                    fo.write('static const uint32_t %s[] = {%s, 0};\n' % (cn, ', '.join('0x%08Xu, 0x%08Xu' % kv for kv in chk)))
                    chk_names[e] = cn
            fo.write('static const GenFunc %s_%s_funcs[] = {\n' % (p, m.name))
            for e, name, res in rows:
                s0 = m.r32(e) or 0
                s1 = m.r32(e + 4) or 0
                fo.write('    {0x%08Xu, %s, {0x%08Xu, 0x%08Xu}, %d, %s},\n' % (e, name, s0, s1, res, chk_names.get(e, 'NULL')))
            fo.write('};\n\n')
            counts.append(len(rows))
        fo.write('const GenModule %s_modules[] = {\n' % p)
        for (m, names, _), n in zip(tables, counts):
            fo.write('    {"%s", 0x%08Xu, %du, %s_%s_funcs, %d},\n' % (m.name, m.base, len(m.data), p, m.name, n))
        fo.write('};\nconst int %s_module_count = %d;\n' % (p, len(tables)))
    sources.append('%s_modules.c' % p)
    with open(os.path.join(out_dir, 'files.cmake'), 'w') as fo:
        fo.write('set(GEN_SOURCES_%s\n' % p.upper())
        for s in sources:
            fo.write('    ${GEN_DIR_%s}/%s\n' % (p.upper(), s))
        fo.write(')\n')
    nf = sum(len(n) for _, n, _r in tables)
    print('%s: %d functions in %d files -> %s' % (game, nf, len(sources), out_dir))


if __name__ == '__main__':
    main()
