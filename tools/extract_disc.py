"""Extract a NiGHTS / Christmas NiGHTS (Saturn) disc image: BIN/CUE, or the ZIP holding it.

python extract_disc.py IMAGE.cue|IMAGE.zip OUT_DIR

Writes:
  OUT_DIR/files/<NAME>        every ISO9660 file, read correctly from the image:
                              - Mode 1 / Mode 2 Form 1 sectors: 2048 bytes of user data each
                              - interleaved Mode 2 streams (the .CPK movies and their .ADP sound
                                share the same sectors, told apart by the XA file number):
                                only the sectors of the file's own channel
                              - files that point into CD-DA tracks (.SFD on these discs: the
                                boss / dream-select / jingle music): not copied, listed instead
  OUT_DIR/system.bin          the first 16 sectors (IP.BIN)
  OUT_DIR/cdda/trackNN.wav    every audio track, 44.1 kHz 16-bit stereo
  OUT_DIR/data.img            the data tracks as raw sectors (2352 bytes, LBA order), for the CD block
  OUT_DIR/toc.txt             track table: number, data/audio, start FAD, sectors; last line: lead-out
  OUT_DIR/disc.json           the track table (start FAD, length) and the file table (name, FAD,
                              size, kind, track), used by the CD-block emulation and the music
                              converter
"""
import json
import os
import re
import struct
import sys
import tempfile
import wave
import zipfile

RAW = 2352


class Disc:
    def __init__(self, cue_path):
        self.tracks = []          # dicts: num, mode, file, fad (absolute), sectors, pregap
        base = os.path.dirname(cue_path)
        cur_file = None
        cur = None
        for line in open(cue_path, encoding='latin-1'):
            line = line.strip()
            m = re.match(r'FILE "(.+)" BINARY', line)
            if m:
                cur_file = os.path.join(base, m.group(1))
                continue
            m = re.match(r'TRACK (\d+) (\S+)', line)
            if m:
                cur = {'num': int(m.group(1)), 'mode': m.group(2), 'file': cur_file, 'index': {}}
                self.tracks.append(cur)
                continue
            m = re.match(r'INDEX (\d+) (\d+):(\d+):(\d+)', line)
            if m:
                mm, ss, ff = int(m.group(2)), int(m.group(3)), int(m.group(4))
                cur['index'][int(m.group(1))] = (mm * 60 + ss) * 75 + ff
        # One BIN per track: absolute LBA = running sum of the file lengths
        files = [t['file'] for t in self.tracks]
        if len(set(files)) != len(files):
            sys.exit('%s: several tracks share one BIN file; one BIN per track is needed '
                     '(the Redump format; split it first, e.g. with binmerge --split)' % cue_path)
        lba = 0
        self.fh = {}
        for t in self.tracks:
            size = os.path.getsize(t['file'])
            t['file_lba'] = lba
            t['file_sectors'] = size // RAW
            t['lba'] = lba + t['index'].get(1, 0)          # INDEX 01 = start of the data
            t['sectors'] = t['file_sectors'] - t['index'].get(1, 0)
            lba += t['file_sectors']
        self.total = lba

    def track_of(self, lba):
        for t in self.tracks:
            if t['file_lba'] <= lba < t['file_lba'] + t['file_sectors']:
                return t
        return None

    def raw(self, lba):
        t = self.track_of(lba)
        if t is None:
            raise ValueError('LBA %d outside the image' % lba)
        f = self.fh.get(t['file'])
        if f is None:
            f = self.fh[t['file']] = open(t['file'], 'rb')
        f.seek((lba - t['file_lba']) * RAW)
        return f.read(RAW)

    def user(self, lba):
        s = self.raw(lba)
        if s[15] == 2:
            return s[24:24 + 2048]
        return s[16:16 + 2048]


def read_dir(disc, lba, size, path=''):
    d = b''.join(disc.user(lba + i) for i in range((size + 2047) // 2048))
    out = []
    i = 0
    while i < len(d):
        L = d[i]
        if L == 0:
            i = (i // 2048 + 1) * 2048
            continue
        flba = struct.unpack('<I', d[i + 2:i + 6])[0]
        fsize = struct.unpack('<I', d[i + 10:i + 14])[0]
        flags = d[i + 25]
        nl = d[i + 32]
        name = d[i + 33:i + 33 + nl]
        pad = 1 - (nl & 1)
        xa = d[i + 33 + nl + pad:i + L]
        i += L
        if name in (b'\x00', b'\x01'):
            continue
        name = name.decode('latin-1').split(';')[0]
        full = path + name
        if flags & 2:
            out += read_dir(disc, flba, fsize, full + '/')
            continue
        attr = struct.unpack('>H', xa[4:6])[0] if len(xa) >= 14 and xa[6:8] == b'XA' else 0
        out.append({'name': full, 'lba': flba, 'size': fsize, 'xa_attr': attr,
                    'xa_file': xa[8] if len(xa) >= 14 else 0})
    return out


def extract(image, out_dir):
    tmp = None
    cue = image
    os.makedirs(out_dir, exist_ok=True)
    if image.lower().endswith('.zip'):
        tmp = tempfile.mkdtemp(prefix='nights_disc_', dir=out_dir if os.path.isdir(out_dir) else None)
        with zipfile.ZipFile(image) as z:
            names = z.namelist()
            print('unzipping %d files to %s' % (len(names), tmp))
            z.extractall(tmp)
            cue = os.path.join(tmp, [n for n in names if n.lower().endswith('.cue')][0])
    disc = Disc(cue)
    os.makedirs(os.path.join(out_dir, 'files'), exist_ok=True)
    os.makedirs(os.path.join(out_dir, 'cdda'), exist_ok=True)

    open(os.path.join(out_dir, 'system.bin'), 'wb').write(b''.join(disc.user(i) for i in range(16)))
    pvd = disc.user(16)
    assert pvd[1:6] == b'CD001', 'no ISO9660 volume'
    root = pvd[156:156 + 34]
    files = read_dir(disc, struct.unpack('<I', root[2:6])[0], struct.unpack('<I', root[10:14])[0])

    audio_tracks = [t for t in disc.tracks if t['mode'] == 'AUDIO']
    for f in files:
        t = disc.track_of(f['lba'])
        f['track'] = t['num'] if t else None
        f['fad'] = f['lba'] + 150
        if t is not None and t['mode'] == 'AUDIO':
            f['kind'] = 'cdda'
            continue
        first = disc.raw(f['lba'])
        if first[15] == 2:
            sub = first[16:20]
            interleaved = bool(f['xa_attr'] & 0x2000) or sub[0] != 0
            f['kind'] = 'xa' if interleaved else 'mode2'
            f['xa_file'] = f['xa_file'] or sub[0]
            f['channel'] = sub[1]
        else:
            f['kind'] = 'data'
        n = (f['size'] + 2047) // 2048
        data = bytearray()
        if f['kind'] == 'xa':
            # The extent of an interleaved file covers the sectors of all its channels:
            # keep the ones whose subheader names this file's channel
            lba = f['lba']
            while len(data) < f['size']:
                s = disc.raw(lba)
                lba += 1
                if s[16] != f['xa_file'] or s[17] != f['channel']:
                    continue
                form2 = s[18] & 0x20
                data += s[24:24 + (2324 if form2 else 2048)]
                if s[18] & 0x80:      # EOF bit of the subheader submode
                    break
            f['sectors_read'] = lba - f['lba']
        else:
            for i in range(n):
                data += disc.user(f['lba'] + i)
        data = bytes(data[:f['size']])
        dst = os.path.join(out_dir, 'files', f['name'])
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'wb').write(data)

    # The data tracks as one raw image (2352 bytes per sector, LBA 0 = first sector of track 1):
    # the CD block emulation reads sectors from it by FAD (= LBA + 150)
    data_tracks = [t for t in disc.tracks if t['mode'] != 'AUDIO']
    with open(os.path.join(out_dir, 'data.img'), 'wb') as fo:
        for t in data_tracks:
            with open(t['file'], 'rb') as fin:
                while True:
                    chunk = fin.read(RAW * 1024)
                    if not chunk:
                        break
                    fo.write(chunk)
    with open(os.path.join(out_dir, 'toc.txt'), 'w') as fo:
        for t in disc.tracks:
            fo.write('%d %s %d %d\n' % (t['num'], 'audio' if t['mode'] == 'AUDIO' else 'data', t['lba'] + 150, t['sectors']))
        fo.write('end %d\n' % (disc.total + 150))

    # Audio tracks as WAV
    for t in audio_tracks:
        path = os.path.join(out_dir, 'cdda', 'track%02d.wav' % t['num'])
        with open(t['file'], 'rb') as fin, wave.open(path, 'wb') as w:
            w.setnchannels(2)
            w.setsampwidth(2)
            w.setframerate(44100)
            fin.seek(t['index'].get(1, 0) * RAW)
            w.writeframes(fin.read())

    info = {
        'tracks': [{'num': t['num'], 'mode': t['mode'], 'fad': t['lba'] + 150, 'sectors': t['sectors'],
                    'pregap': t['index'].get(1, 0)} for t in disc.tracks],
        'files': files,
    }
    json.dump(info, open(os.path.join(out_dir, 'disc.json'), 'w'), indent=1)
    print('%d files, %d audio tracks -> %s' % (len(files), len(audio_tracks), out_dir))
    for f in files:
        if f['kind'] == 'cdda':
            print('  %-14s -> audio track %d' % (f['name'], f['track']))
    for fh in disc.fh.values():
        fh.close()
    if tmp:
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    extract(sys.argv[1], sys.argv[2])
