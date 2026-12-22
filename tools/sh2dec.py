"""SH-2 (SH7604) instruction decoder.

Shared by the disassembler, the code analyser and the static recompiler.
decode(op) returns an Insn with the mnemonic, the operand fields and the
control-flow class, so that every tool interprets an opcode the same way.

Control-flow classes (Insn.flow):
  None      ordinary instruction
  'bra'     unconditional PC-relative branch, delay slot      (bra)
  'braf'    unconditional register-relative branch, delay slot (braf Rn)
  'jmp'     unconditional indirect jump, delay slot           (jmp @Rn)
  'bsr'     PC-relative call, delay slot                      (bsr)
  'bsrf'    register-relative call, delay slot                (bsrf Rn)
  'jsr'     indirect call, delay slot                         (jsr @Rn)
  'rts'     return, delay slot
  'rte'     return from exception, delay slot
  'bt','bf' conditional branch, no delay slot
  'bts','bfs' conditional branch with delay slot
  'trapa'   software trap
  'sleep'
"""
from dataclasses import dataclass


@dataclass
class Insn:
    op: int
    mn: str          # mnemonic, e.g. 'mov.l'
    fmt: str         # operand format key used by the code generator
    n: int = 0
    m: int = 0
    imm: int = 0     # immediate / displacement (already scaled, signed where it applies)
    flow: str = None
    delay: bool = False   # has a delay slot
    illegal: bool = False

    def text(self, pc=None):
        return disasm(self, pc)


def _s8(x):
    return x - 0x100 if x & 0x80 else x


def _s12(x):
    return x - 0x1000 if x & 0x800 else x


_ZERO_OPS = {
    0x0008: ('clrt', None), 0x0009: ('nop', None), 0x000B: ('rts', 'rts'),
    0x0018: ('sett', None), 0x0019: ('div0u', None), 0x001B: ('sleep', 'sleep'),
    0x0028: ('clrmac', None), 0x002B: ('rte', 'rte'),
}

_OP4_N = {   # 0x4nXX single-register forms
    0x00: 'shll', 0x01: 'shlr', 0x02: 'sts.l mach', 0x03: 'stc.l sr', 0x04: 'rotl', 0x05: 'rotr',
    0x06: 'lds.l mach', 0x07: 'ldc.l sr', 0x08: 'shll2', 0x09: 'shlr2', 0x0A: 'lds mach',
    0x0B: 'jsr', 0x0E: 'ldc sr',
    0x10: 'dt', 0x11: 'cmp/pz', 0x12: 'sts.l macl', 0x13: 'stc.l gbr', 0x15: 'cmp/pl',
    0x16: 'lds.l macl', 0x17: 'ldc.l gbr', 0x18: 'shll8', 0x19: 'shlr8', 0x1A: 'lds macl',
    0x1B: 'tas.b', 0x1E: 'ldc gbr',
    0x20: 'shal', 0x21: 'shar', 0x22: 'sts.l pr', 0x23: 'stc.l vbr', 0x24: 'rotcl', 0x25: 'rotcr',
    0x26: 'lds.l pr', 0x27: 'ldc.l vbr', 0x28: 'shll16', 0x29: 'shlr16', 0x2A: 'lds pr',
    0x2B: 'jmp', 0x2E: 'ldc vbr',
}

_OP2 = ['mov.b st', 'mov.w st', 'mov.l st', None, 'mov.b push', 'mov.w push', 'mov.l push', 'div0s',
        'tst', 'and', 'xor', 'or', 'cmp/str', 'xtrct', 'mulu.w', 'muls.w']
_OP3 = ['cmp/eq', None, 'cmp/hs', 'cmp/ge', 'div1', 'dmulu.l', 'cmp/hi', 'cmp/gt',
        'sub', None, 'subc', 'subv', 'add', 'dmuls.l', 'addc', 'addv']
_OP6 = ['mov.b ld', 'mov.w ld', 'mov.l ld', 'mov', 'mov.b pop', 'mov.w pop', 'mov.l pop', 'not',
        'swap.b', 'swap.w', 'negc', 'neg', 'extu.b', 'extu.w', 'exts.b', 'exts.w']


def decode(op):
    h = op >> 12
    n = (op >> 8) & 15
    m = (op >> 4) & 15
    lo = op & 15
    i8 = op & 0xFF
    I = lambda mn, fmt, **k: Insn(op, mn, fmt, n=n, m=m, **k)

    if h == 0:
        if op in _ZERO_OPS:
            mn, fl = _ZERO_OPS[op]
            return I(mn, 'z', flow=fl, delay=fl in ('rts', 'rte'))
        if lo == 2 and m <= 2:
            return I('stc', ['sr', 'gbr', 'vbr'][m])
        if lo == 3 and m == 0:
            return I('bsrf', 'n', flow='bsrf', delay=True)
        if lo == 3 and m == 2:
            return I('braf', 'n', flow='braf', delay=True)
        if lo in (4, 5, 6):
            return I(['mov.b', 'mov.w', 'mov.l'][lo - 4], 'st_r0')
        if lo == 7:
            return I('mul.l', 'nm')
        if i8 == 0x29:
            return I('movt', 'n')
        if lo == 0xA and m <= 2:
            return I('sts', ['mach', 'macl', 'pr'][m])
        if lo in (0xC, 0xD, 0xE):
            return I(['mov.b', 'mov.w', 'mov.l'][lo - 0xC], 'ld_r0')
        if lo == 0xF:
            return I('mac.l', 'nm')
    elif h == 1:
        return I('mov.l', 'st_disp', imm=lo * 4)
    elif h == 2:
        mn = _OP2[lo]
        if mn:
            return I(mn, 'nm')
    elif h == 3:
        mn = _OP3[lo]
        if mn:
            return I(mn, 'nm')
    elif h == 4:
        if lo == 0xF:
            return I('mac.w', 'nm')
        mn = _OP4_N.get(i8)
        if mn:
            if mn == 'jsr':
                return I('jsr', 'n', flow='jsr', delay=True)
            if mn == 'jmp':
                return I('jmp', 'n', flow='jmp', delay=True)
            return I(mn, 'n')
    elif h == 5:
        return I('mov.l', 'ld_disp', imm=lo * 4)
    elif h == 6:
        return I(_OP6[lo], 'nm')
    elif h == 7:
        return I('add', 'imm_n', imm=_s8(i8))
    elif h == 8:
        if n == 0:
            return I('mov.b', 'st_r0_disp', imm=lo)
        if n == 1:
            return I('mov.w', 'st_r0_disp', imm=lo * 2)
        if n == 4:
            return I('mov.b', 'ld_r0_disp', imm=lo)
        if n == 5:
            return I('mov.w', 'ld_r0_disp', imm=lo * 2)
        if n == 8:
            return I('cmp/eq', 'imm_r0', imm=_s8(i8))
        if n == 9:
            return I('bt', 'br8', imm=_s8(i8) * 2, flow='bt')
        if n == 0xB:
            return I('bf', 'br8', imm=_s8(i8) * 2, flow='bf')
        if n == 0xD:
            return I('bt/s', 'br8', imm=_s8(i8) * 2, flow='bts', delay=True)
        if n == 0xF:
            return I('bf/s', 'br8', imm=_s8(i8) * 2, flow='bfs', delay=True)
    elif h == 9:
        return I('mov.w', 'pcrel', imm=i8 * 2)
    elif h == 0xA:
        return I('bra', 'br12', imm=_s12(op & 0xFFF) * 2, flow='bra', delay=True)
    elif h == 0xB:
        return I('bsr', 'br12', imm=_s12(op & 0xFFF) * 2, flow='bsr', delay=True)
    elif h == 0xC:
        sub = n
        if sub in (0, 1, 2):
            return I(['mov.b', 'mov.w', 'mov.l'][sub], 'st_gbr', imm=i8 << sub)
        if sub == 3:
            return I('trapa', 'imm', imm=i8, flow='trapa')
        if sub in (4, 5, 6):
            return I(['mov.b', 'mov.w', 'mov.l'][sub - 4], 'ld_gbr', imm=i8 << (sub - 4))
        if sub == 7:
            return I('mova', 'mova', imm=i8 * 4)
        return I(['tst', 'and', 'xor', 'or', 'tst.b', 'and.b', 'xor.b', 'or.b'][sub - 8],
                 'imm_r0' if sub < 0xC else 'imm_gbr', imm=i8)
    elif h == 0xD:
        return I('mov.l', 'pcrel', imm=i8 * 4)
    elif h == 0xE:
        return I('mov', 'imm_n', imm=_s8(i8))
    return Insn(op, '.word', 'illegal', illegal=True)


def branch_target(ins, pc):
    """Static target of a PC-relative branch / call / PC-relative load, or None."""
    if ins.fmt in ('br8', 'br12'):
        return pc + 4 + ins.imm
    if ins.fmt == 'pcrel':
        if ins.mn == 'mov.w':
            return pc + 4 + ins.imm
        return ((pc + 4) & ~3) + ins.imm
    if ins.fmt == 'mova':
        return ((pc + 4) & ~3) + ins.imm
    return None


def disasm(ins, pc=None):
    n, m, imm, f, mn = ins.n, ins.m, ins.imm, ins.fmt, ins.mn
    R = lambda x: 'r%d' % x
    if f == 'illegal':
        return '.word 0x%04X' % ins.op
    if f == 'z':
        return mn
    if f in ('sr', 'gbr', 'vbr'):
        return '%s %s,%s' % (mn, f, R(n)) if mn == 'stc' else '%s %s,%s' % (mn, f, R(n))
    if f in ('mach', 'macl', 'pr'):
        return 'sts %s,%s' % (f, R(n))
    if f == 'n':
        if mn in ('jsr', 'jmp'):
            return '%s @%s' % (mn, R(n))
        if mn in ('bsrf', 'braf', 'movt', 'dt', 'cmp/pz', 'cmp/pl', 'tas.b'):
            return '%s %s' % (mn, '@' + R(n) if mn == 'tas.b' else R(n))
        if ' ' in mn:                       # 'sts.l pr' etc.
            base, reg = mn.split(' ')
            if base.startswith(('sts.l', 'stc.l')):
                return '%s %s,@-%s' % (base, reg, R(n))
            if base.startswith(('lds.l', 'ldc.l')):
                return '%s @%s+,%s' % (base, R(n), reg)
            return '%s %s,%s' % (base, R(n), reg)
        return '%s %s' % (mn, R(n))
    if f == 'nm':
        base = mn.split(' ')[0]
        if mn.endswith(' st'):
            return '%s %s,@%s' % (base, R(m), R(n))
        if mn.endswith(' push'):
            return '%s %s,@-%s' % (base, R(m), R(n))
        if mn.endswith(' ld'):
            return '%s @%s,%s' % (base, R(m), R(n))
        if mn.endswith(' pop'):
            return '%s @%s+,%s' % (base, R(m), R(n))
        if mn in ('mac.l', 'mac.w'):
            return '%s @%s+,@%s+' % (mn, R(m), R(n))
        return '%s %s,%s' % (mn, R(m), R(n))
    if f == 'st_r0':
        return '%s %s,@(r0,%s)' % (mn, R(m), R(n))
    if f == 'ld_r0':
        return '%s @(r0,%s),%s' % (mn, R(m), R(n))
    if f == 'st_disp':
        return '%s %s,@(%d,%s)' % (mn, R(m), imm, R(n))
    if f == 'ld_disp':
        return '%s @(%d,%s),%s' % (mn, imm, R(m), R(n))
    if f == 'imm_n':
        return '%s #%d,%s' % (mn, imm, R(n))
    if f == 'st_r0_disp':
        return '%s r0,@(%d,%s)' % (mn, imm, R(m))
    if f == 'ld_r0_disp':
        return '%s @(%d,%s),r0' % (mn, imm, R(m))
    if f == 'imm_r0':
        return '%s #%d,r0' % (mn, imm)
    if f == 'imm_gbr':
        return '%s #%d,@(r0,gbr)' % (mn, imm)
    if f in ('br8', 'br12'):
        return '%s 0x%08X' % (mn, pc + 4 + imm) if pc is not None else '%s .%+d' % (mn, imm + 4)
    if f == 'pcrel':
        t = branch_target(ins, pc) if pc is not None else None
        return '%s @(0x%08X),%s' % (mn, t, R(n)) if t is not None else '%s @(%d,pc),%s' % (mn, imm, R(n))
    if f == 'mova':
        t = branch_target(ins, pc) if pc is not None else None
        return 'mova @(0x%08X),r0' % t if t is not None else 'mova @(%d,pc),r0' % imm
    if f == 'st_gbr':
        return '%s r0,@(%d,gbr)' % (mn, imm)
    if f == 'ld_gbr':
        return '%s @(%d,gbr),r0' % (mn, imm)
    if f == 'imm':
        return '%s #%d' % (mn, imm)
    return mn


if __name__ == '__main__':
    import struct
    import sys
    data = open(sys.argv[1], 'rb').read()
    base = int(sys.argv[2], 16)
    start = int(sys.argv[3], 16)
    end = int(sys.argv[4], 16)
    for pc in range(start, end, 2):
        op = struct.unpack('>H', data[pc - base:pc - base + 2])[0]
        print('%08X  %04X  %s' % (pc, op, decode(op).text(pc)))
