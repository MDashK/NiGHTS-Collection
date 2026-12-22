"""Instruction-level fuzz of the C interpreter against an independent SH-2 implementation.

python tests/opfuzz.py PATH_TO_SH2_PY OUT.bin [CASES]
PATH_TO_SH2_PY: the tools/sh2.py of the Sega Rally PSP project (a separate SH-2 interpreter).
Writes the cases (memory image, start state, expected end state and stores) for tests/opfuzz.c.
Only non-branch instructions; registers point into high work RAM half of the time.
"""
import importlib.util
import os
import random
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
from sh2dec import decode  # noqa: E402

spec = importlib.util.spec_from_file_location('sh2ref', sys.argv[1])
ref = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ref)
out_path = sys.argv[2]
ncases = int(sys.argv[3]) if len(sys.argv) > 3 else 200000

rnd = random.Random(1234)
ops = [o for o in range(65536) if not decode(o).illegal and decode(o).flow is None]
print(len(ops), 'opcodes')

mem = ref.Mem()
image = bytes(rnd.getrandbits(8) for _ in range(0x100000))
PC_BASE = 0x06040000


def state(cpu):
    return [cpu.r[i] & 0xFFFFFFFF for i in range(16)] + [cpu.sr, cpu.gbr, cpu.vbr, cpu.mach & 0xFFFFFFFF,
                                                        cpu.macl & 0xFFFFFFFF, cpu.pr]


cases = []
skipped = 0
for k in range(ncases):
    op = ops[k % len(ops)] if k < len(ops) * 2 else rnd.choice(ops)
    cpu = ref.CPU(mem)
    mem.hw[:] = image
    for i in range(16):
        cpu.r[i] = (0x06080000 + (rnd.getrandbits(16) & ~3)) if rnd.random() < 0.5 else rnd.getrandbits(32)
        if rnd.random() < 0.1:
            cpu.r[i] = rnd.choice([0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x8000, 0xFFFF])
    cpu.r[15] = 0x06090000 + (rnd.getrandbits(12) & ~3)
    cpu.sr = rnd.getrandbits(10) & 0x3F3
    cpu.gbr = 0x060A0000 + (rnd.getrandbits(12) & ~3)
    cpu.vbr = 0x06000000
    cpu.mach = rnd.getrandbits(32)
    cpu.macl = rnd.getrandbits(32)
    cpu.pr = rnd.getrandbits(32) & ~1
    pc = PC_BASE + (rnd.getrandbits(10) << 1)
    mem.hw[pc - 0x06000000:pc - 0x06000000 + 2] = struct.pack('>H', op)
    start = state(cpu)
    stores = []
    mem.watch = lambda a, size, v: stores.append((a & 0xFFFFFFFF, size, v & ((1 << (8 * size)) - 1)))
    try:
        f = cpu._decode(op, pc)
        npc = f(pc)
    except Exception:
        skipped += 1
        mem.watch = None
        continue
    mem.watch = None
    cases.append((op, pc, start, state(cpu), npc, stores[:8]))

with open(out_path, 'wb') as fo:
    fo.write(image)
    fo.write(struct.pack('<I', len(cases)))
    for op, pc, st, en, npc, stores in cases:
        fo.write(struct.pack('<III', op, pc, npc))
        fo.write(struct.pack('<22I', *st))
        fo.write(struct.pack('<22I', *en))
        fo.write(struct.pack('<I', len(stores)))
        for i in range(8):
            a, size, v = stores[i] if i < len(stores) else (0, 0, 0)
            fo.write(struct.pack('<III', a, size, v))
print(len(cases), 'cases,', skipped, 'skipped by the reference ->', out_path)
