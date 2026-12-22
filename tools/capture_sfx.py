"""Cut the launcher's sound effects out of NiGHTS itself, with the headless test build.

python3 tools/capture_sfx.py [--host BIN] [--extracted DIR] [--keep RUN_DIR] [--shot N]
  --host       the test runner made by tests/build_host.sh nights GEN_DIR (this tool builds
               nothing); default ${HOST_WORK:-$HOME/.cache/nights_host}/nights/nights_host
  --extracted  holds nights/ as made by extract_disc.py; default $EXTRACTED, else ../extracted
               next to the repository
  --keep       run in RUN_DIR and keep it (audio.wav, log.txt, pictures with --shot)
  --shot N     with --keep: a picture every N frames, to see which screen each press lands on

The runner plays from power-on with NO_CDDA=1, so its audio.wav holds only the SCSP: the sound
effects, without the CD music the menus play. A fixed list of presses (PAD below) goes through
the title screen and the diary select to the dream select; the sound after each press of
interest is cut from its onset to where it has died away (-60 dB below its peak, a short fade at
the end), peak-normalised to -6 dBFS and written as 44.1 kHz 16-bit stereo WAV:

  EXTRACTED/nights/sfx/move.wav     diary select, cursor down: the menu cursor sound
  EXTRACTED/nights/sfx/select.wav   dream select, A: the confirm sound that starts a dream
  EXTRACTED/nights/sfx/alt/         other menu sounds to try instead (copy one over the above):
                                    title_start.wav (Start on the title screen), diary_new_game.wav
                                    (A on NEW GAME, long)

tools/prepare_vita_data.py copies sfx/*.wav for the Vita launcher. Everything written comes from
your own disc: do not share it.
"""
import argparse
import array
import math
import os
import resource
import shutil
import subprocess
import sys
import tempfile
import wave

RATE = 44100
SPF = 882                    # samples per frame at 50 Hz (the European discs)
# frame:buttons, held 6 frames (host_main.c); the game answers a press 6..9 frames later
PAD = ','.join([
    '1400:S',                # opening movie -> title screen
    '1650:S',                # title -> diary select (CD-DA track 17)
    '1900:D',                # diary select: cursor down        -> move
    '2000:U',                #               cursor up
    '2100:A',                #               A on NEW GAME      -> name entry
    '2600:A',                # name entry: a letter
    '2700:S',                #             cursor to END
    '2850:A',                #             END                -> dream select
    '3550:A',                # dream select: A                  -> select, the dream starts
])
FRAMES = 3700
# (file, frame of the press, last frame the sound may reach)
CUTS = [
    ('move.wav', 1900, 2000),
    ('select.wav', 3550, 3700),
    ('alt/title_start.wav', 1650, 1780),
    ('alt/diary_new_game.wav', 2100, 2600),
]
ONSET = 32                   # |sample| that counts as sound (-60 dBFS); the SCSP is 0 in silence
FLOOR_DB = -60.0             # the end: every 10 ms block below this, relative to the peak ...
GAP_MS = 100                 # ... for this long (a later sound is another event)
FADE_MS = 40                 # ends on the last sample above the floor (see cut)
TARGET = 0.5                 # peak after normalising: -6 dBFS
MAX_GAIN = 4.0


def db(x):
    return 20.0 * math.log10(max(x, 1e-9))


def run_game(host, disc, out, shot):
    def big_stack():
        # the recompiled code nests deeply (host_run.sh does ulimit -s 262144)
        soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
        want = 256 << 20
        if hard != resource.RLIM_INFINITY and hard < want:
            want = hard
        resource.setrlimit(resource.RLIMIT_STACK, (want, hard))
    env = dict(os.environ, NO_CDDA='1')
    cmd = [host, 'nights', disc, out, '-frames', str(FRAMES), '-shot', str(shot), '-log', '1', '-pad', PAD]
    print('running %s (%d frames)' % (os.path.basename(host), FRAMES))
    r = subprocess.run(cmd, env=env, preexec_fn=big_stack, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode != 0:
        sys.exit('the runner failed (%d):\n%s' % (r.returncode, '\n'.join(r.stdout.splitlines()[-10:])))
    with open(os.path.join(out, 'log.txt'), errors='replace') as f:
        log = f.read()
    if 'CD-DA: track 17' not in log:
        sys.exit('the run never reached the diary select (no "CD-DA: track 17" in %s/log.txt)' % out)


def read_wav(path):
    with wave.open(path, 'rb') as w:
        if w.getnchannels() != 2 or w.getsampwidth() != 2 or w.getframerate() != RATE:
            sys.exit('%s: expected 44.1 kHz 16-bit stereo' % path)
        a = array.array('h')
        a.frombytes(w.readframes(w.getnframes()))
    if sys.byteorder == 'big':
        a.byteswap()
    return a


def write_wav(path, a):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    b = array.array('h', a)
    if sys.byteorder == 'big':
        b.byteswap()
    tmp = path + '.part'
    with wave.open(tmp, 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(b.tobytes())
    os.replace(tmp, path)


def block_peak(a, i, n):
    """the largest |sample| of the n stereo samples from i (both channels)"""
    seg = a[i * 2:(i + n) * 2]
    return max(max(seg), -min(seg)) if seg else 0


def cut(a, press, limit, name):
    total = len(a) // 2
    s0, s_end = press * SPF, min(limit * SPF, total)
    onset = None
    for i in range(s0, min(s0 + 50 * SPF, s_end)):
        if abs(a[i * 2]) >= ONSET or abs(a[i * 2 + 1]) >= ONSET:
            onset = i
            break
    if onset is None:
        sys.exit('%s: no sound within 1 s of the press at frame %d (did the run reach that screen? try --keep DIR --shot 10)' % (name, press))
    blk = RATE // 100
    peak = block_peak(a, onset, s_end - onset)
    floor = max(peak * 10 ** (FLOOR_DB / 20.0), ONSET / 4)
    # the end: the last loud 10 ms block before GAP_MS of quiet; what comes after is another event
    end, quiet, i = onset + blk, 0, onset
    while i < s_end:
        if block_peak(a, i, blk) >= floor:
            end, quiet = i + blk, 0
        else:
            quiet += 10
            if quiet >= GAP_MS:
                break
        i += blk
    later = i < s_end and block_peak(a, i, s_end - i) >= floor
    start = max(s0, onset - RATE // 500)       # 2 ms of the silence before the attack
    stop = min(end + RATE // 100, total)       # and 10 ms after the last audible block
    # the fade ends on the last sample above the floor, not at stop: when the game itself stops
    # the sound (select.wav: the dream starts loading) it is still loud there, and a fade placed
    # after it would only fall on the silence that follows (a hard cut)
    last = min(end, total)
    while last > onset and max(abs(a[(last - 1) * 2]), abs(a[(last - 1) * 2 + 1])) < floor:
        last -= 1
    gain = min(TARGET * 32767.0 / peak, MAX_GAIN)
    out = []
    n = stop - start
    fade = RATE * FADE_MS // 1000
    clipped = 0
    for k in range(n):
        left = last - start - k                # samples until the end of the fade
        g = gain if left >= fade else gain * max(left, 0) / fade
        for c in (0, 1):
            v = int(round(a[(start + k) * 2 + c] * g))
            if v > 32767 or v < -32768:
                clipped += 1
                v = 32767 if v > 0 else -32768
            out.append(v)
    # one event: inside the cut nothing comes back to -20 dB once it has decayed below -40 dB
    hits, low = 0, False
    for j in range(onset, end, blk):
        b = block_peak(a, j, blk)
        if b < peak * 0.01:
            low = True
        elif b >= peak * 0.1 and low:
            hits, low = hits + 1, False
    return {
        'out': out, 'onset_frame': onset / SPF, 'len_s': n / RATE, 'peak_in': peak,
        'peak_out': max(abs(v) for v in out), 'gain_db': db(gain), 'clipped': clipped,
        'hits': hits, 'later': later,
    }


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--host', default=os.path.join(os.environ.get('HOST_WORK', os.path.expanduser('~/.cache/nights_host')), 'nights', 'nights_host'))
    ap.add_argument('--extracted', default=os.environ.get('EXTRACTED', os.path.normpath(os.path.join(here, '..', '..', 'extracted'))))
    ap.add_argument('--keep', metavar='RUN_DIR')
    ap.add_argument('--shot', type=int, default=0)
    o = ap.parse_args()
    disc = os.path.join(o.extracted, 'nights')
    if not os.access(o.host, os.X_OK):
        sys.exit('%s: no test runner (build it: tests/build_host.sh nights GEN_DIR)' % o.host)
    if not os.path.isfile(os.path.join(disc, 'data.img')):
        sys.exit('%s: no extracted disc (tools/extract_disc.py)' % disc)
    run_dir = o.keep or tempfile.mkdtemp(prefix='nights_sfx_')
    os.makedirs(run_dir, exist_ok=True)
    try:
        run_game(o.host, disc, run_dir, o.shot if o.keep else 0)
        a = read_wav(os.path.join(run_dir, 'audio.wav'))
        sfx = os.path.join(disc, 'sfx')
        for name, press, limit in CUTS:
            r = cut(a, press, limit, name)
            write_wav(os.path.join(sfx, name), r['out'])
            print('%-24s press frame %d, onset frame %.1f: %.2f s, peak %d (%.1f dBFS) x %+.1f dB -> %.1f dBFS, '
                  '%d clipped, %d later attacks%s' % (name, press, r['onset_frame'], r['len_s'], r['peak_in'], db(r['peak_in'] / 32768.0),
                                                      r['gain_db'], db(r['peak_out'] / 32768.0), r['clipped'], r['hits'],
                                             ', more sound before the next press' if r['later'] else ''))
        print('written to %s' % sfx)
    finally:
        if not o.keep:
            shutil.rmtree(run_dir, ignore_errors=True)


if __name__ == '__main__':
    main()
