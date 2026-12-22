"""Find the code and literals the game rewrites through its patch tables.

python find_patches.py GAME FILES_DIR PRS_DIR      (prints the list; recomp.py calls find())

At start-up the games rewrite parts of their own code with a small routine that walks a table of
{address, pointer to the values per mode, size} entries (ended by a negative address) and writes
the value of the current mode at each address. Both games use it for their renderers: in the mode
the European discs run in here, the projection's "sub r1,r0" (y - y/8) become "nop" and literals 0
become 0xE000 (the scale of the vertical frustum test). The static recompiler, which reads
instructions and literals from the image, must not take those words as constants (recomp.py makes
the list itself with find()).

The routines are found by their loop
    mov.l @r2,r8 / cmp/pz r8 / bf / mov.l @(4,r2),r9 / mov.l @(8,r2),r10 / add r3,r9 / mov.l @r9,r0 / tst r10,r10
and the tables by their callers: "mov.l @(disp,pc),r2" (the table) shortly before
"mov.l @(disp,pc),r0 / jsr @r0" with r0 a routine that holds that loop.

Output, one line per rewritten word: MODULE ADDRESS SIZE VALUE... (hex; SIZE 2 or 4 bytes; the
values each mode can write; for SIZE 2 the 16-bit words). Size fields other than 0 are taken as 4
bytes (one routine writes a byte, another two halves: 4 covers both).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze  # noqa: E402

LOOP = (0x6822, 0x4811, None, 0x5921, 0x5A22, 0x393C, 0x6092, 0x2AA8)
MAX_ENTRIES = 64
MODES = 3                    # values per entry the routines can pick (NiGHTS: 3, Christmas: 2 or 3)


def holds_loop(mod, a):
    for s in range(a, min(a + 0x40, mod.base + len(mod.data) - 16), 2):
        if all(w is None or mod.r16(s + 2 * k) == w for k, w in enumerate(LOOP)):
            return True
    return False


def pcrel_long(mod, a):
    """(register, value) of "mov.l @(disp,pc),Rn" at a, else None."""
    op = mod.r16(a)
    if op >> 12 != 0xD:
        return None
    t = ((a + 4) & ~3) + (op & 0xFF) * 4
    if not mod.valid(t):
        return None
    return (op >> 8) & 15, mod.r32(t)


def tables(prog):
    """(module, address of the caller, table address) for every call of a patch routine."""
    out = []
    for mod in prog.modules:
        end = mod.base + len(mod.data) - 2
        for j in range(mod.base + 4, end, 2):
            if mod.r16(j) != 0x400B:                       # jsr @r0
                continue
            regs = {}
            for a in range(j - 2, max(mod.base, j - 10) - 2, -2):
                r = pcrel_long(mod, a)
                if r and r[0] not in regs:
                    regs[r[0]] = r[1]
            if 0 not in regs or 2 not in regs:
                continue
            rt = regs[0]
            home = prog.home(mod, rt)
            if home is None or not holds_loop(home, rt):
                continue
            out.append((mod, j, regs[2]))
    return out


def entries(prog, mod, t):
    """The entries of the table at t: (target, values pointer, size field)."""
    home = prog.home(mod, t)
    if home is None:
        return []
    out = []
    for k in range(MAX_ENTRIES):
        a = t + 12 * k
        if not home.valid(a + 11):
            break
        target = home.r32(a)
        if target & 0x80000000:
            break
        out.append((target, home.r32(a + 4), home.r32(a + 8)))
    return out


def find(prog):
    """{(module name, address): (size in bytes, {values}), [where]} of every word the patch tables
    rewrite (the values each mode can write; 16-bit words for size 2)."""
    seen = {}
    for mod, call, t in tables(prog):
        for target, vals, size in entries(prog, mod, t):
            a = target & 0x07FFFFFF
            vm = prog.home(mod, vals)
            values = [vm.r32(vals + 4 * k) for k in range(MODES) if vm and vm.valid(vals + 4 * k + 3)]
            n = 2 if size == 0 else 4
            if n == 2:
                values = [v & 0xFFFF for v in values]
            tm = prog.home(mod, a)
            key = (tm.name if tm else mod.name, a)
            if key not in seen:
                seen[key] = (n, set(), [])
            seen[key][1].update(values)
            seen[key][2].append('%s %08X' % (mod.name, t))
    return seen


def main():
    game, files_dir, prs_dir = sys.argv[1:4]
    prog = analyze.Program(game, files_dir, prs_dir)
    print('# The words %s rewrites at run time through its patch tables:' % game)
    print('# MODULE ADDRESS SIZE VALUE...   # table')
    for (name, a), (n, values, where) in sorted(find(prog).items()):
        fmt = '%04X' if n == 2 else '%08X'
        print('%s %08X %d %s   # table %s' % (name, a, n, ' '.join(fmt % v for v in sorted(values)), ', '.join(where)))


if __name__ == '__main__':
    main()
