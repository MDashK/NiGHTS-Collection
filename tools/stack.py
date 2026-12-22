"""Guest call chain from a host run's hwram.bin: python stack.py RUN_DIR R15 [GAME]
Lists the words on the SH-2 stack that are return addresses (the word before them is a call)."""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sh2dec import decode  # noqa: E402

run, r15 = sys.argv[1], int(sys.argv[2], 16)
ram = open(os.path.join(run, 'hwram.bin'), 'rb').read()
for a in range(r15, min(r15 + 0x400, 0x06100000), 4):
    v = struct.unpack('>I', ram[a - 0x06000000:a - 0x06000000 + 4])[0]
    if 0x06004000 <= v < 0x06100000 and not v & 1:
        o = v - 0x06000000
        prev = struct.unpack('>H', ram[o - 4:o - 2])[0]
        ins = decode(prev)
        if ins.flow in ('bsr', 'jsr', 'bsrf'):
            print('%08X: return to %08X (after %s)' % (a, v, ins.text(v - 4)))
