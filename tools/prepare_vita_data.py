"""Gather what the Vita needs from your extracted discs into one folder to copy to the memory card.

python prepare_vita_data.py EXTRACTED_DIR OUT_DIR
  EXTRACTED_DIR: holds nights/, xmas/ and/or nightsu/, xmasu/ (the USA discs) as made by extract_disc.py (and
                 conv_cdda.sh for cd/)
  OUT_DIR:       gets NightsCollection/<game>/ with data.img, toc.txt, files/0NIGHTS, cd/*.ogg,
                 and sfx/*.wav when there are any (nights/sfx: the launcher's cursor and select
                 sounds, made by capture_sfx.py; without them the launcher is silent there);
                 copy NightsCollection to ux0:data/ on the Vita.
Everything in OUT_DIR comes from your own discs: do not share it.
"""
import os
import shutil
import sys


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.exists(dst) and os.path.getsize(dst) == os.path.getsize(src) and os.path.getmtime(dst) >= os.path.getmtime(src):
        return False
    shutil.copy2(src, dst)
    return True


def main():
    src_root, out_root = sys.argv[1], sys.argv[2]
    found = 0
    for game in ('nights', 'nightsu', 'xmas', 'xmasu'):
        src = os.path.join(src_root, game)
        if not os.path.isfile(os.path.join(src, 'data.img')):
            print('%s: not extracted (no %s), skipped' % (game, os.path.join(src, 'data.img')))
            continue
        dst = os.path.join(out_root, 'NightsCollection', game)
        n = 0
        for rel in ('data.img', 'toc.txt', os.path.join('files', '0NIGHTS')):
            n += copy(os.path.join(src, rel), os.path.join(dst, rel))
        cd = os.path.join(src, 'cd')
        oggs = sorted(f for f in os.listdir(cd) if f.endswith('.ogg')) if os.path.isdir(cd) else []
        if not oggs:
            print('%s: no cd/*.ogg (run tools/conv_cdda.sh): the CD music will be silent' % game)
        for f in oggs:
            n += copy(os.path.join(cd, f), os.path.join(dst, 'cd', f))
        sfx = os.path.join(src, 'sfx')
        for f in sorted(os.listdir(sfx)) if os.path.isdir(sfx) else []:
            if f.endswith('.wav'):
                n += copy(os.path.join(sfx, f), os.path.join(dst, 'sfx', f))
        size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(dst) for f in fs)
        print('%s: %d files updated, %.0f MB in %s' % (game, n, size / 1e6, dst))
        found += 1
    if not found:
        sys.exit('nothing to prepare')
    print('Copy %s to ux0:data/ on the Vita.' % os.path.join(out_root, 'NightsCollection'))


if __name__ == '__main__':
    main()
