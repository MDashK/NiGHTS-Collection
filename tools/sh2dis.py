"""Annotated SH-2 disassembly of a game's code (main program or an overlay).

python sh2dis.py GAME START [END|+COUNT] [--module NAME]
  GAME: nights | xmas; addresses in hex. Literal-pool loads show their value and, for hardware
  addresses, the register name. Reads the files from ../../extracted/<game>/files and
  ../../work/prs/<game> (override with NIGHTS_EXTRACTED / NIGHTS_PRS).
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sh2dec import decode, branch_target  # noqa: E402
from games import GAMES, MAIN_BASE  # noqa: E402

HW = {
    0xFFFFFE10: 'FRT_TIER', 0xFFFFFE11: 'FRT_FTCSR', 0xFFFFFE12: 'FRT_FRCH', 0xFFFFFE16: 'FRT_TCR',
    0xFFFFFE17: 'FRT_TOCR', 0xFFFFFE60: 'INTC_IPRB', 0xFFFFFE62: 'INTC_VCRA', 0xFFFFFE64: 'INTC_VCRB',
    0xFFFFFE66: 'INTC_VCRC', 0xFFFFFE68: 'INTC_VCRD', 0xFFFFFE71: 'DMAC_DRCR0', 0xFFFFFE72: 'DMAC_DRCR1',
    0xFFFFFE80: 'WDT_WTCSR', 0xFFFFFE91: 'SBYCR', 0xFFFFFE92: 'CCR', 0xFFFFFEE0: 'INTC_ICR',
    0xFFFFFEE2: 'INTC_IPRA', 0xFFFFFEE4: 'INTC_VCRWDT', 0xFFFFFF00: 'DIVU_DVSR', 0xFFFFFF04: 'DIVU_DVDNT',
    0xFFFFFF08: 'DIVU_DVCR', 0xFFFFFF0C: 'DIVU_VCRDIV', 0xFFFFFF10: 'DIVU_DVDNTH', 0xFFFFFF14: 'DIVU_DVDNTL',
    0xFFFFFF80: 'DMAC_SAR0', 0xFFFFFF84: 'DMAC_DAR0', 0xFFFFFF88: 'DMAC_TCR0', 0xFFFFFF8C: 'DMAC_CHCR0',
    0xFFFFFF90: 'DMAC_SAR1', 0xFFFFFF94: 'DMAC_DAR1', 0xFFFFFF98: 'DMAC_TCR1', 0xFFFFFF9C: 'DMAC_CHCR1',
    0xFFFFFFA0: 'DMAC_VCRDMA0', 0xFFFFFFA8: 'DMAC_VCRDMA1', 0xFFFFFFB0: 'DMAC_DMAOR',
    0x06000300: 'BIOS_SETUINT', 0x06000304: 'BIOS_GETUINT', 0x06000310: 'BIOS_SETSINT',
    0x06000314: 'BIOS_GETSINT', 0x06000320: 'BIOS_CHGSYSCK', 0x06000324: 'BIOS_SYSCK',
    0x06000330: 'BIOS_TASSEM', 0x06000334: 'BIOS_CLRSEM', 0x06000340: 'BIOS_CHGSCUIM',
    0x06000344: 'BIOS_SETSCUIM', 0x06000348: 'BIOS_SCUIM',
    0x21000000: 'SINIT(slave FRT input)', 0x21800000: 'MINIT(master FRT input)',
}


def hwname(v):
    a = v & 0xFFFFFFFF
    if a in HW:
        return HW[a]
    b = a & 0x0FFFFFFF if a < 0xF0000000 else a
    if 0x05C00000 <= b < 0x05C80000:
        return 'VDP1_VRAM+%X' % (b - 0x05C00000)
    if 0x05C80000 <= b < 0x05CC0000:
        return 'VDP1_FB+%X' % (b - 0x05C80000)
    if 0x05D00000 <= b < 0x05D00020:
        return 'VDP1_REG+%X' % (b - 0x05D00000)
    if 0x05E00000 <= b < 0x05E80000:
        return 'VDP2_VRAM+%X' % (b - 0x05E00000)
    if 0x05F00000 <= b < 0x05F01000:
        return 'VDP2_CRAM+%X' % (b - 0x05F00000)
    if 0x05F80000 <= b < 0x05F80200:
        return 'VDP2_REG+%X' % (b - 0x05F80000)
    if 0x05FE0000 <= b < 0x05FE0100:
        return 'SCU+%X' % (b - 0x05FE0000)
    if 0x05A00000 <= b < 0x05A80000:
        return 'SND_RAM+%X' % (b - 0x05A00000)
    if 0x05B00000 <= b < 0x05B00EE4:
        return 'SCSP+%X' % (b - 0x05B00000)
    if 0x00100000 <= b < 0x00100080:
        return 'SMPC+%X' % (b - 0x00100000)
    if 0x05800000 <= b < 0x05900000:
        return 'CDBLOCK+%X' % (b - 0x05800000)
    if 0x00180000 <= b < 0x00190000:
        return 'BACKUP_RAM+%X' % (b - 0x00180000)
    return None


def load(game):
    here = os.path.dirname(os.path.abspath(__file__))
    ext = os.environ.get('NIGHTS_EXTRACTED', os.path.join(here, '..', '..', 'extracted'))
    prs = os.environ.get('NIGHTS_PRS', os.path.join(here, '..', '..', 'work', 'prs'))
    mods = {'main': (MAIN_BASE, open(os.path.join(ext, game, 'files', '0NIGHTS'), 'rb').read())}
    for name, base in GAMES[game]['overlays']:
        mods[name] = (base, open(os.path.join(prs, game, name + '.bin'), 'rb').read())
    return mods


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    mod = 'main'
    if '--module' in sys.argv:
        mod = sys.argv[sys.argv.index('--module') + 1]
        args.remove(mod)
    game = args[0]
    start = int(args[1], 16)
    if len(args) > 2:
        end = start + 2 * int(args[2][1:]) if args[2].startswith('+') else int(args[2], 16)
    else:
        end = start + 0x80
    base, data = load(game)[mod]
    r32 = lambda a: struct.unpack('>I', data[a - base:a - base + 4])[0]
    r16 = lambda a: struct.unpack('>H', data[a - base:a - base + 2])[0]
    for pc in range(start, end, 2):
        op = r16(pc)
        ins = decode(op)
        t = '%08X  %04X  %s' % (pc, op, ins.text(pc))
        if ins.fmt == 'pcrel':
            la = branch_target(ins, pc)
            v = r32(la) if ins.mn == 'mov.l' else (r16(la) ^ 0x8000) - 0x8000
            t += '   ; =%08X' % (v & 0xFFFFFFFF)
            n = hwname(v)
            if n:
                t += ' ' + n
        print(t)


if __name__ == '__main__':
    main()
