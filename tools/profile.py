"""Group a host run's profile.txt (pc samples) by function: python profile.py GAME RUN_DIR [N]"""
import bisect
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze  # noqa: E402

here = os.path.dirname(os.path.abspath(__file__))
game, run = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
ext = os.path.join(here, '..', '..', 'extracted', game, 'files')
prs = os.path.join(here, '..', '..', 'work', 'prs', game)
prog = analyze.Program(game, ext, prs)
entries = analyze.discover(prog, False)
starts = sorted((e, m) for m in entries for e in entries[m])
keys = [e for e, _ in starts]
tot = {}
total = 0
for line in open(os.path.join(run, 'profile.txt')):
    pc, n = line.split()
    pc, n = int(pc, 16), int(n)
    total += n
    i = bisect.bisect_right(keys, pc) - 1
    k = '%s %08X' % (starts[i][1], starts[i][0]) if i >= 0 else '?'
    tot[k] = tot.get(k, 0) + n
for k, n in sorted(tot.items(), key=lambda x: -x[1])[:top]:
    print('%6.2f%%  %s' % (100.0 * n / total, k))
