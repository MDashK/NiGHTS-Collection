"""Read a PS Vita crash dump (ux0:data/psp2core-*.psp2dmp): threads, why each stopped, registers,
and where the program counters are in the application (through addr2line on the unstripped ELF).

python vita_core.py CORE.psp2dmp [ELF] [MODULE]
  ELF:    the unstripped ELF of the VPK that crashed, as a WSL path (vita/build.sh copies it to
          vita/out/NightsCollection.elf, e.g. /mnt/e/.../vita/out/NightsCollection.elf); without it
          only the raw addresses are printed. Run it from PowerShell (Git Bash rewrites /paths).
  MODULE: the module name in the dump (default: nights)
addr2line is run through WSL (arm-vita-eabi-addr2line of the VitaSDK).
"""
import gzip
import re
import struct
import subprocess
import sys

STOP = {0: 'none', 0x30002: 'undefined instruction', 0x30003: 'prefetch abort', 0x30004: 'data abort',
        0x60080: 'division by zero'}


def notes(core):
    phoff, = struct.unpack_from('<I', core, 0x1C)
    phentsize, phnum = struct.unpack_from('<HH', core, 0x2A)
    out = {}
    for i in range(phnum):
        p_type, p_off, _, _, p_fs = struct.unpack_from('<5I', core, phoff + i * phentsize)
        if p_type != 4:
            continue
        o, end = p_off, p_off + p_fs
        while o < end:
            nsz, dsz, _ = struct.unpack_from('<3I', core, o)
            o += 12
            name = core[o:o + nsz].rstrip(b'\0').decode(errors='replace')
            o += (nsz + 3) & ~3
            out[name] = core[o:o + dsz]
            o += (dsz + 3) & ~3
    return out


def entries(blob):
    n = struct.unpack_from('<I', blob, 4)[0]
    o = 8
    for _ in range(n):
        size = struct.unpack_from('<I', blob, o)[0]
        yield blob[o:o + size]
        o += size


def text_base(mod_info, module):
    i = mod_info.find(module.encode() + b'\0')
    if i < 0:
        return None
    w = struct.unpack_from('<12I', mod_info, i + 28)
    return w[6]          # the first segment's load address (text)


def addr2line(elf, addrs):
    if not elf or not addrs:
        return {}
    cmd = ['wsl', '-d', 'Ubuntu', '--', '/usr/local/vitasdk/bin/arm-vita-eabi-addr2line', '-f', '-C', '-e', elf]
    cmd += ['0x%x' % a for a in addrs]
    try:
        lines = subprocess.run(cmd, capture_output=True, text=True, timeout=60).stdout.splitlines()
    except (OSError, subprocess.TimeoutExpired):
        return {}
    return {a: '%s (%s)' % (lines[2 * k], lines[2 * k + 1]) for k, a in enumerate(addrs) if 2 * k + 1 < len(lines)}


def main():
    core = gzip.open(sys.argv[1]).read()
    elf = sys.argv[2] if len(sys.argv) > 2 else None
    module = sys.argv[3] if len(sys.argv) > 3 else 'nights'
    n = notes(core)
    base = text_base(n.get('MODULE_INFO', b''), module)
    print('module %s text at %s' % (module, hex(base) if base else '?'))
    regs = {}
    for e in entries(n['THREAD_REG_INFO']):
        uid = struct.unpack_from('<I', e, 4)[0]
        regs[uid] = struct.unpack_from('<17I', e, 8)
    threads = []
    for e in entries(n['THREAD_INFO']):
        uid = struct.unpack_from('<I', e, 4)[0]
        name = e[8:40].split(b'\0')[0].decode(errors='replace')
        w = struct.unpack_from('<%dI' % ((len(e) - 40) // 4), e, 40)
        threads.append((uid, name, w[19] if len(w) > 19 else 0))
    # ELF addresses: the application is linked at 0x81000000 and loaded at base
    def to_elf(a):
        return a - base + 0x81000000 if base and base <= a < base + 0x2000000 else None
    want = []
    for uid, _, _ in threads:
        r = regs.get(uid)
        if r:
            for a in (r[15], r[14]):
                x = to_elf(a & ~1)
                if x:
                    want.append(x)
    where = addr2line(elf, sorted(set(want)))
    for uid, name, stop in threads:
        r = regs.get(uid)
        print('\n%-24s uid %08x  stop: %s' % (name, uid, STOP.get(stop, hex(stop))))
        if not r:
            continue
        print('  ' + ' '.join('r%d=%08x' % (i, r[i]) for i in range(13)))
        print('  sp=%08x lr=%08x pc=%08x cpsr=%08x' % (r[13], r[14], r[15], r[16]))
        for label, a in (('pc', r[15]), ('lr', r[14])):
            x = to_elf(a & ~1)
            if x:
                print('  %s -> %08x %s' % (label, x, where.get(x, '')))


if __name__ == '__main__':
    main()
