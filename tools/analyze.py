"""Find the functions of a game's SH-2 code: the main program and every code overlay.

python analyze.py GAME FILES_DIR PRS_DIR [OUT_DIR]
  GAME       nights | xmas (see games.py)
  FILES_DIR  extracted/<game>/files (0NIGHTS)
  PRS_DIR    the decompressed overlays (find_overlays.py output: <NAME>.bin)
Writes OUT_DIR/functions_<game>.txt (one line per function: module entry size) and a report.

How it works
  * Recursive descent from the entry points, with a small constant propagation inside each
    function, so that "mov.l @(disp,pc),rN ; jsr @rN" (the usual call), "mov.l ; jmp @rN" (tail
    jump) and the switch tables of the Hitachi compiler ("mov.w @(r0,rT),r0 ; add rT,r0 ;
    jmp @r0", 16-bit offsets from the table) are resolved.
  * Code pointers stored as data (handlers of objects and tasks, called through registers) are
    found by scanning every aligned word of each module for addresses that land in code of that
    module (or of the main program) and decode as valid code.
  * Entry points the runtime meets that the analysis missed are listed by the game in
    missing.txt; put them in tools/entries_<game>.txt ("MODULE ADDRESS" per line) and run again.

A function body is everything reachable from its entry by branches that stay in the function; it
stops at other entry points (those become tail calls). Overlays share address ranges, so every
module is analysed on its own, with the main program always visible.
"""
import os
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sh2dec import decode, branch_target  # noqa: E402
from games import GAMES, MAIN_BASE  # noqa: E402

MAX_TABLE = 256
CALLER_SAVED = range(0, 8)


class Module:
    def __init__(self, name, base, data):
        self.name = name
        self.base = base
        self.data = data
        self.end = base + len(data)
        self._dec = {}

    def valid(self, a):
        return self.base <= a < self.end - 1

    def r16(self, a):
        o = a - self.base
        return struct.unpack('>H', self.data[o:o + 2])[0]

    def r32(self, a):
        o = a - self.base
        if o < 0 or o + 4 > len(self.data):
            return None
        return struct.unpack('>I', self.data[o:o + 4])[0]

    def insn(self, a):
        i = self._dec.get(a)
        if i is None:
            i = self._dec[a] = decode(self.r16(a))
        return i


class Program:
    def __init__(self, game, files_dir, prs_dir):
        cfg = GAMES[game]
        self.game = game
        self.prefix = cfg['prefix']
        self.main = Module('main', MAIN_BASE, open(os.path.join(files_dir, '0NIGHTS'), 'rb').read())
        self.overlays = []
        for name, base in cfg['overlays']:
            self.overlays.append(Module(name, base, open(os.path.join(prs_dir, name + '.bin'), 'rb').read()))
        self.modules = [self.main] + self.overlays

    def home(self, mod, a):
        """Module holding code address a, seen from mod (its own range first, then main)."""
        if mod.valid(a):
            return mod
        if self.main.valid(a):
            return self.main
        return None

    def overlays_at(self, a):
        return [m for m in self.overlays if m.valid(a)]


# ---- constant propagation ------------------------------------------------------------------
# state: tuple of 16 values; None = unknown, ('c', v) constant, ('t16', base) a 16-bit word read
# from table base, ('j16', base) table base + such a word, ('t32', base) a long read from base

UNK = (None,) * 16


def meet(a, b):
    if a is None:
        return b
    return tuple(x if x == y else None for x, y in zip(a, b))


def setr(st, n, v):
    s = list(st)
    s[n] = v
    return tuple(s)


def transfer(mod, a, ins, st):
    """State after instruction ins at a."""
    n, m, mn, f = ins.n, ins.m, ins.mn, ins.fmt
    c = lambda r: st[r][1] if st[r] is not None and st[r][0] == 'c' else None
    if f == 'pcrel':
        t = branch_target(ins, a)
        if mod.valid(t):
            v = mod.r32(t) if mn == 'mov.l' else (mod.r16(t) ^ 0x8000) - 0x8000
            return setr(st, n, ('c', v & 0xFFFFFFFF))
        return setr(st, n, None)
    if f == 'mova':
        return setr(st, 0, ('c', branch_target(ins, a)))
    if mn == 'mov' and f == 'imm_n':
        return setr(st, n, ('c', ins.imm & 0xFFFFFFFF))
    if mn == 'mov' and f == 'nm':
        return setr(st, n, st[m])
    if mn == 'add' and f == 'imm_n':
        v = c(n)
        return setr(st, n, ('c', (v + ins.imm) & 0xFFFFFFFF) if v is not None else None)
    if f == 'ld_r0' and c(m) is not None:
        if mn == 'mov.w':
            return setr(st, n, ('t16', c(m)))
        if mn == 'mov.l':
            return setr(st, n, ('t32', c(m)))
    if f == 'ld_r0' and c(0) is not None and m != 0:
        # @(r0,Rm) with the table in r0 (mova table,r0 ; mov.w @(r0,rI),rX)
        if mn == 'mov.w':
            return setr(st, n, ('t16', c(0)))
        if mn == 'mov.l':
            return setr(st, n, ('t32', c(0)))
    if mn == 'add' and f == 'nm':
        x, y = st[n], st[m]
        if x and y:
            if x[0] == 't16' and y[0] == 'c' and y[1] == x[1]:
                return setr(st, n, ('j16', x[1]))
            if y[0] == 't16' and x[0] == 'c' and x[1] == y[1]:
                return setr(st, n, ('j16', y[1]))
            if x[0] == 'c' and y[0] == 'c':
                return setr(st, n, ('c', (x[1] + y[1]) & 0xFFFFFFFF))
        return setr(st, n, None)
    if mn in ('shll', 'shll2', 'shll8', 'shll16') and st[n] and st[n][0] in ('t16',):
        return setr(st, n, None)
    # Anything else that writes a register makes it unknown
    w = written(ins)
    for r in w:
        st = setr(st, r, None)
    return st


def written(ins):
    """General registers an instruction writes (conservative)."""
    f, mn, n, m = ins.fmt, ins.mn, ins.n, ins.m
    if f in ('z', 'br8', 'br12', 'imm', 'illegal', 'st_r0', 'st_disp', 'st_r0_disp', 'st_gbr', 'imm_gbr'):
        return ()
    if f == 'nm':
        if mn.endswith(' st') or mn in ('tst', 'cmp/eq', 'cmp/hs', 'cmp/ge', 'cmp/hi', 'cmp/gt', 'cmp/str',
                                         'div0s', 'mul.l', 'mulu.w', 'muls.w', 'dmulu.l', 'dmuls.l'):
            return ()
        if mn.endswith(' push'):
            return (n,)
        if mn.endswith(' pop'):
            return (n, m)
        if mn in ('mac.l', 'mac.w'):
            return (n, m)
        return (n,)
    if f in ('ld_r0_disp', 'ld_gbr', 'mova'):
        return (0,)
    if f == 'imm_r0':
        return (0,) if mn in ('and', 'xor', 'or') else ()
    if f in ('sr', 'gbr', 'vbr', 'mach', 'macl', 'pr', 'ld_r0', 'ld_disp', 'imm_n', 'pcrel'):
        return (n,)
    if f == 'n':
        if mn in ('jsr', 'jmp', 'bsrf', 'braf', 'cmp/pz', 'cmp/pl', 'tas.b') or mn.startswith(('lds ', 'ldc ')):
            return ()
        return (n,)
    return ()


# ---- function walk -------------------------------------------------------------------------

class Func:
    def __init__(self, mod, entry):
        self.mod = mod
        self.entry = entry
        self.body = {}          # addr -> Insn (instructions executed as normal instructions)
        self.slots = set()      # addresses of delay-slot instructions
        self.calls = {}         # addr of call -> target or None (dynamic)
        self.jumps = {}         # addr of jmp/braf/bra leaving the function -> ('tail', t) | ('table', [t]) | ('dyn',)
        self.bad = None         # reason the walk failed (illegal instruction, left the module)


def walk(prog, mod, entry, entries, limit=None):
    """Body of the function at entry. entries: set of known entry points of mod (stop there)."""
    fn = Func(mod, entry)
    states = {}
    work = [(entry, UNK)]
    count = 0
    while work:
        a, st = work.pop()
        old = states.get(a)
        new = meet(old, st)
        if old is not None and new == old:
            continue
        states[a] = new
        st = new
        if not mod.valid(a):
            fn.bad = 'left module at %08X' % a
            return fn
        if a != entry and a in entries:
            continue                                   # falls / branches into another function
        ins = mod.insn(a)
        count += 1
        if limit and count > limit:
            fn.bad = 'too long'
            return fn
        if ins.illegal:
            fn.bad = 'illegal %04X at %08X' % (ins.op, a)
            return fn
        fn.body[a] = ins

        def slot():
            sa = a + 2
            if not mod.valid(sa):
                return None
            si = mod.insn(sa)
            if si.illegal or si.flow is not None:
                return None
            fn.slots.add(sa)
            return transfer(mod, sa, si, st_pre)

        fl = ins.flow
        st_pre = st
        if fl is None or fl in ('trapa', 'sleep'):
            work.append((a + 2, transfer(mod, a, ins, st)))
            continue
        if fl in ('bt', 'bf'):
            t = branch_target(ins, a)
            work.append((a + 2, st))
            work.append((t, st))
            continue
        s2 = slot()
        if s2 is None:
            fn.bad = 'bad delay slot at %08X' % (a + 2)
            return fn
        if fl in ('bts', 'bfs'):
            work.append((a + 4, s2))
            work.append((branch_target(ins, a), s2))
            continue
        if fl in ('rts', 'rte'):
            continue
        if fl == 'bra':
            t = branch_target(ins, a)
            if mod.valid(t):
                work.append((t, s2))
            else:
                fn.jumps[a] = ('tail', t)
            continue
        if fl in ('bsr', 'jsr', 'bsrf'):
            if fl == 'bsr':
                t = branch_target(ins, a)
            else:
                v = st_pre[ins.n]
                t = v[1] if v and v[0] == 'c' else None
                if t is not None and fl == 'bsrf':
                    t = (a + 4 + t) & 0xFFFFFFFF
            fn.calls[a] = t
            after = s2
            for r in CALLER_SAVED:
                after = setr(after, r, None)
            work.append((a + 4, after))
            continue
        if fl in ('jmp', 'braf'):
            v = st_pre[ins.n]
            if v and v[0] == 'c':
                t = v[1] if fl == 'jmp' else (a + 4 + v[1]) & 0xFFFFFFFF
                if mod.valid(t) and t not in entries and t != entry and t in states:
                    fn.jumps[a] = ('inner', t)          # jump back inside the function
                    work.append((t, s2))
                else:
                    fn.jumps[a] = ('tail', t)
                continue
            tbl = None
            if v and v[0] == 'j16' and fl == 'jmp':
                tbl = read_table16(mod, v[1], v[1])
            elif v and v[0] == 't16' and fl == 'braf':
                tbl = read_table16(mod, v[1], a + 4)
            elif v and v[0] == 't32' and fl == 'jmp':
                tbl = read_table32(mod, v[1])
            if tbl:
                fn.jumps[a] = ('table', tbl)
                for t in tbl:
                    if t not in entries:
                        work.append((t, s2))
            else:
                fn.jumps[a] = ('dyn',)
            continue
    return fn


def plausible(mod, t):
    return mod.valid(t) and not (t & 1) and not mod.insn(t).illegal


def read_table16(mod, table, rel):
    out = []
    lowest = None
    for i in range(MAX_TABLE):
        a = table + i * 2
        if not mod.valid(a) or (lowest is not None and a >= lowest and lowest > table):
            break
        t = (rel + ((mod.r16(a) ^ 0x8000) - 0x8000)) & 0xFFFFFFFF
        if not plausible(mod, t):
            break
        out.append(t)
        if t > table and (lowest is None or t < lowest):
            lowest = t
    return out


def read_table32(mod, table):
    out = []
    for i in range(MAX_TABLE):
        t = mod.r32(table + i * 4)
        if t is None or not plausible(mod, t):
            break
        out.append(t)
    return out


# ---- discovery -----------------------------------------------------------------------------

def load_extra(game):
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'entries_%s.txt' % game)
    out = []
    if os.path.exists(path):
        for line in open(path):
            p = line.split('#')[0].split()
            if len(p) >= 2:
                out.append((p[0], int(p[1], 16)))
    return out


def discover(prog, verbose=True):
    entries = {m.name: set() for m in prog.modules}
    rejected = defaultdict(set)
    byname = {m.name: m for m in prog.modules}
    entries['main'].add(MAIN_BASE)
    for m in prog.overlays:
        # Overlays are entered at their base (+0 / +4 seen in the loader callers)
        for off in (0, 4):
            if plausible(m, m.base + off):
                entries[m.name].add(m.base + off)
    for name, a in load_extra(prog.game):
        entries[name].add(a)

    def add(mod_from, t):
        """A call / jump / pointer target seen from mod_from."""
        if t is None or t & 1:
            return
        if mod_from.valid(t):
            targets = [mod_from]
        elif prog.main.valid(t):
            targets = [prog.main]
        else:
            targets = prog.overlays_at(t)        # main reaching into the overlay area
        for m in targets:
            if t in entries[m.name] or t in rejected[m.name]:
                continue
            f = walk(prog, m, t, set(), limit=4000)
            if f.bad:
                rejected[m.name].add(t)
            else:
                entries[m.name].add(t)
                pending.append((m, t))

    pending = [(byname[n], a) for n in entries for a in entries[n]]
    done = set()
    rounds = 0
    while pending:
        rounds += 1
        while pending:
            m, e = pending.pop()
            if (m.name, e) in done:
                continue
            done.add((m.name, e))
            f = walk(prog, m, e, set())
            for t in f.calls.values():
                add(m, t)
            for j in f.jumps.values():
                if j[0] == 'tail':
                    add(m, j[1])
        # Code pointers in data
        for m in prog.modules:
            code = set()
            for (mn, e) in done:
                if mn == m.name:
                    pass
            for o in range(0, len(m.data) - 3, 4):
                v = struct.unpack('>I', m.data[o:o + 4])[0]
                if v & 1:
                    continue
                if m.valid(v) or (m is not prog.main and prog.main.valid(v)):
                    add(m, v)
    if verbose:
        print('discovery: %d rounds' % rounds)
    return entries


def build(prog, entries):
    """Final bodies (stopping at entry points)."""
    funcs = {}
    for m in prog.modules:
        es = entries[m.name]
        for e in sorted(es):
            funcs[(m.name, e)] = walk(prog, m, e, es)
    return funcs


def main():
    game, files_dir, prs_dir = sys.argv[1:4]
    out_dir = sys.argv[4] if len(sys.argv) > 4 else '.'
    prog = Program(game, files_dir, prs_dir)
    entries = discover(prog)
    funcs = build(prog, entries)
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, 'functions_%s.txt' % game), 'w') as f:
        for (mn, e), fn in sorted(funcs.items()):
            f.write('%s %08X %d%s\n' % (mn, e, len(fn.body), ' BAD ' + fn.bad if fn.bad else ''))
    for m in prog.modules:
        fs = [fn for (mn, e), fn in funcs.items() if mn == m.name]
        covered = set()
        for fn in fs:
            covered |= set(fn.body) | fn.slots
        dyn = sum(1 for fn in fs for j in fn.jumps.values() if j[0] == 'dyn')
        tables = sum(1 for fn in fs for j in fn.jumps.values() if j[0] == 'table')
        dcalls = sum(1 for fn in fs for t in fn.calls.values() if t is None)
        print('%-9s %3d KB  %5d functions  %6d insns (%3d%% of bytes)  tables %3d  dyn jumps %3d  dyn calls %4d' % (
            m.name, len(m.data) // 1024, len(fs), len(covered), 200 * len(covered) // len(m.data),
            tables, dyn, dcalls))


if __name__ == '__main__':
    main()
