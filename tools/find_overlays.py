"""Decompress every PRS of a game and find which are SH-2 code overlays and where they run.

python find_overlays.py ROOT_DIR OUT_DIR
Writes OUT_DIR/<name>.bin (decompressed) and prints a table:
  name  size  code-score  best base  (hits)
The base is guessed from the literal pools: a code overlay calls its own functions through
absolute addresses (mov.l @(disp,pc),rN ; jsr @rN), so the right base makes many of those
constants land on function prologues inside the file.
"""
import os
import struct
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from prs import decompress
from sh2dec import decode

PROLOGUE = {0x4F22, 0x2FE6, 0x2FD6, 0x2FC6, 0x2FB6, 0x2FA6, 0x2F96, 0x2F86}


MAIN_RANGE = (0x06004000, 0x06004000)


def analyse(d):
    words = len(d) // 2
    ops = struct.unpack('>%dH' % words, d[:words * 2])
    n_pro = sum(1 for o in ops if o == 0x4F22)
    n_rts = sum(1 for o in ops if o == 0x000B)
    # jsr targets: mov.l @(disp,pc),Rn followed within 6 insns by jsr @Rn
    cand = []
    for i, o in enumerate(ops):
        if (o >> 12) == 0xD:
            rn = (o >> 8) & 15
            for j in range(i + 1, min(i + 8, words)):
                if ops[j] == (0x400B | (rn << 8)) or ops[j] == (0x402B | (rn << 8)):
                    pc = i * 2
                    lit = ((pc + 4) & ~3) + (o & 0xFF) * 4
                    if lit + 4 <= len(d):
                        cand.append(struct.unpack('>I', d[lit:lit + 4])[0])
                    break
    # base guess: target - offset where offset is a prologue
    pro_offs = set(i * 2 for i, o in enumerate(ops) if o in PROLOGUE)
    votes = Counter()
    for t in cand:
        if t & 1 or MAIN_RANGE[0] <= t < MAIN_RANGE[1]:
            continue
        for off in pro_offs:
            b = t - off
            if b & 0xFFF == 0 and (0x06000000 <= b < 0x06100000 or 0x00200000 <= b < 0x00300000):
                votes[b] += 1
    best = votes.most_common(2)
    return n_pro, n_rts, len(cand), best


def main():
    global MAIN_RANGE
    root, out = sys.argv[1], sys.argv[2]
    main_len = os.path.getsize(os.path.join(root, '0NIGHTS'))
    MAIN_RANGE = (0x06004000, 0x06004000 + main_len)
    os.makedirs(out, exist_ok=True)
    for name in sorted(os.listdir(root)):
        if not name.endswith(('.PRS', '.PRX')):
            continue
        src = open(os.path.join(root, name), 'rb').read()
        try:
            d = decompress(src)
        except Exception as e:  # noqa
            print('%-14s DECOMPRESS FAIL %s' % (name, e))
            continue
        open(os.path.join(out, name[:-4] + '.bin'), 'wb').write(d)
        n_pro, n_rts, ncand, best = analyse(d)
        flag = 'CODE' if n_pro > 10 and ncand > 10 else ''
        bs = ' '.join('%08X(%d)' % b for b in best)
        print('%-14s %8d  pro=%-5d rts=%-5d jsr=%-5d %-4s %s' % (name, len(d), n_pro, n_rts, ncand, flag, bs))


if __name__ == '__main__':
    main()
