// Sources.cs - where the disc comes from: a CUE sheet (one BIN per track or one BIN for all), a
// ZIP with one, a whole raw image without a CUE sheet (IMG, MDF, BIN), or the disc in a CD drive.
using System.Globalization;

namespace NightsConv;

/// <summary>A CD audio track: 44.1 kHz 16-bit stereo, 2352 bytes per sector. One reader at a time.</summary>
public abstract class AudioTrack : IDisposable
{
    public int Number;
    public long Sectors;
    /// <summary>Reads up to count sectors from sector first of the track; returns how many.</summary>
    public abstract int Read(long first, int count, byte[] buf);
    public virtual void Dispose() { }
}

public abstract class DiscSource : IRawSectors, IDisposable
{
    public string Description = "";
    public readonly List<AudioTrack> Audio = new();
    public abstract void ReadRaw(long lba, int count, byte[] buf, int offset);
    /// <summary>Called with the identified disc: checks the image against its layout and returns the
    /// track table to write (the disc's own, unless this pressing is laid out in another way).</summary>
    public abstract List<DiscTrack> Layout(KnownDisc disc, Action<string> log);
    public virtual void Dispose() { foreach (var a in Audio) a.Dispose(); }

    public const string Wanted = "Use the BIN/CUE of the disc, or the disc itself.";

    /// <summary>tempDir: where a ZIP's files are unpacked while they are read (null: the user's TEMP).</summary>
    public static DiscSource Open(string path, Action<string> log, string tempDir = null)
    {
        path = path.Trim();
        string root = Path.GetPathRoot(Path.GetFullPath(path.EndsWith(':') ? path + "\\" : path));
        if (root.Length >= 2 && root[1] == ':' && new DriveInfo(root).DriveType == DriveType.CDRom)
            return new DriveSource(new CdDrive(root[..2]), root[..2], log);
        if (Directory.Exists(path)) {
            var cues = Directory.GetFiles(path, "*.cue");
            if (cues.Length != 1) throw new InvalidDataException("Choose the image's .cue file, not a folder.");
            path = cues[0];
        }
        if (!File.Exists(path)) throw new FileNotFoundException("File not found: " + path);
        string ext = Path.GetExtension(path).ToLowerInvariant(), name = Path.GetFileName(path), dir = Path.GetDirectoryName(Path.GetFullPath(path));
        switch (ext) {
        case ".zip": {
            var z = new ZipFiles(path, tempDir ?? Path.GetTempPath());
            try {
                string pick = z.Names.FirstOrDefault(n => n.EndsWith(".cue", StringComparison.OrdinalIgnoreCase))
                              ?? z.Names.FirstOrDefault(n => Path.GetExtension(n).ToLowerInvariant() is ".img" or ".mdf")
                              ?? throw new InvalidDataException("There is no CUE sheet in this ZIP.");
                return OpenIn(z, pick, log);
            } catch { z.Dispose(); throw; }
        }
        case ".cue": case ".bin": case ".img": case ".mdf": case ".ccd": case ".mds": case ".sub":
            return OpenIn(new FolderFiles(dir), name, log);
        case ".iso":
            throw new InvalidDataException("An ISO does not hold everything on this disc (its movies and its music are missing). " + Wanted);
        case ".chd":
            throw new InvalidDataException("CHD is not read directly: make a BIN/CUE of it first (chdman extractcd -i disc.chd -o disc.cue -ob disc.bin).");
        case ".7z": case ".rar":
            throw new InvalidDataException("Unpack the " + ext[1..].ToUpperInvariant() + " first, then choose the .cue file (a ZIP is read directly).");
        }
        throw new InvalidDataException("Choose a .cue (or a .zip with it), or the CD drive with the disc in it.");
    }

    static DiscSource OpenIn(ImageFiles files, string name, Action<string> log)
    {
        string ext = Path.GetExtension(name).ToLowerInvariant();
        if (ext is ".ccd" or ".sub") name = Path.ChangeExtension(name, ".img");
        if (ext == ".mds") name = Path.ChangeExtension(name, ".mdf");
        if (ext is ".bin" or ".img") {                       // its CUE sheet, when there is one
            string cue = files.Names.FirstOrDefault(n => n.Equals(Path.ChangeExtension(name, ".cue"), StringComparison.OrdinalIgnoreCase))
                         ?? files.Names.FirstOrDefault(n => n.EndsWith(".cue", StringComparison.OrdinalIgnoreCase) &&
                                files.Lines(n).Any(l => l.Contains(name, StringComparison.OrdinalIgnoreCase)));
            if (cue != null) {
                log("Using the CUE sheet " + cue);
                name = cue;
            }
        }
        return name.EndsWith(".cue", StringComparison.OrdinalIgnoreCase) ? new CueSource(files, name, log) : new WholeImageSource(files, name);
    }
}

/// <summary>Raw sectors in a file: the file's first byte, the bytes from one to the next.</summary>
sealed class RawFile : IDisposable
{
    readonly Stream _s;
    readonly long _start;
    readonly int _stride;
    public RawFile(Stream s, long start = 0, int stride = SaturnDisc.Raw) { _s = s; _start = start; _stride = stride; }
    public int Read(long sector, int count, byte[] buf, int offset)
    {
        const int Raw = SaturnDisc.Raw;
        _s.Position = _start + sector * _stride;
        if (_stride == Raw) return _s.ReadAtLeast(buf.AsSpan(offset, count * Raw), count * Raw, false) / Raw;
        var one = new byte[_stride];
        for (int i = 0; i < count; i++) {
            if (_s.ReadAtLeast(one, _stride, false) < Raw) return i;
            Buffer.BlockCopy(one, 0, buf, offset + i * Raw, Raw);
        }
        return count;
    }
    public void Dispose() => _s.Dispose();
}

/// <summary>An audio track inside an image file.</summary>
sealed class FileAudio : AudioTrack
{
    readonly Func<RawFile> _open;
    readonly long _first;
    readonly bool _swap;
    RawFile _f;
    public FileAudio(int number, long sectors, Func<RawFile> open, long first, bool swap)
    {
        Number = number; Sectors = sectors; _open = open; _first = first; _swap = swap;
    }
    public override int Read(long first, int count, byte[] buf)
    {
        int n = (int)Math.Min(count, Sectors - first);
        if (n <= 0) return 0;
        _f ??= _open();
        n = _f.Read(_first + first, n, buf, 0);
        if (_swap) for (int i = 0; i + 1 < n * SaturnDisc.Raw; i += 2) (buf[i], buf[i + 1]) = (buf[i + 1], buf[i]);
        return n;
    }
    public override void Dispose() { _f?.Dispose(); _f = null; }
}

public sealed class CueSource : DiscSource
{
    sealed class Track
    {
        public int Number;
        public string File;
        public bool Audio, Swap;
        public long Data;                       // the sectors' first byte in the file (WAVE)
        public long Index0 = -1, Index1 = -1;   // sectors from the start of the file
        public long Pregap;                     // sectors that are not in the file
        public long Start, Count;               // its sectors in the file (the pregap it has there included)
        public long Lba;                        // of INDEX 01
        public RawFile Open;
        public long First => Lba - (Index1 - Start);   // LBA of Start
    }

    readonly ImageFiles _files;
    readonly List<Track> _tracks = new();
    readonly List<Track> _data;

    public CueSource(ImageFiles files, string cue, Action<string> log)
    {
        _files = files;
        string file = null;
        string kind = "";
        Track t = null;
        var missing = new List<string>();
        foreach (var line in files.Lines(cue)) {
            var p = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (p.Length < 2) continue;
            switch (p[0].ToUpperInvariant()) {
            case "FILE": {
                int q1 = line.IndexOf('"'), q2 = line.LastIndexOf('"');
                file = q1 >= 0 && q2 > q1 ? line[(q1 + 1)..q2] : p[1];
                kind = p[^1].ToUpperInvariant();
                if (!files.Has(file)) missing.Add(file);
                break;
            }
            case "TRACK":
                t = new Track { Number = int.Parse(p[1], CultureInfo.InvariantCulture), File = file, Swap = kind == "MOTOROLA" };
                string mode = p.Length > 2 ? p[2].ToUpperInvariant() : "AUDIO";
                t.Audio = mode == "AUDIO";
                if (!t.Audio && !mode.EndsWith("/2352"))
                    throw new InvalidDataException($"Track {t.Number} of this image is {mode}: only images with whole sectors (2352 bytes) have everything the games read.");
                if (kind != "BINARY" && kind != "MOTOROLA" && kind != "WAVE")
                    throw new InvalidDataException($"Track {t.Number} of this image is a {kind} file: an image with BIN tracks is needed.");
                if (kind == "WAVE") t.Data = -1;
                _tracks.Add(t);
                break;
            case "INDEX" when t != null:
                if (int.Parse(p[1]) == 0) t.Index0 = Msf(p[2]); else if (int.Parse(p[1]) == 1) t.Index1 = Msf(p[2]);
                break;
            case "PREGAP" when t != null: t.Pregap = Msf(p[1]); break;
            }
        }
        if (_tracks.Count == 0 || _tracks[0].Audio) throw new InvalidDataException("This CUE sheet's first track is not a data track: not a Saturn disc.");
        // renamed images: the sheet of one BIN still names the old file
        if (missing.Count == 1 && _tracks.All(x => x.File == missing[0]) && files.Has(Path.ChangeExtension(cue, ".bin"))) {
            log($"The CUE sheet names {missing[0]}: using {Path.ChangeExtension(cue, ".bin")}");
            foreach (var x in _tracks) x.File = Path.ChangeExtension(cue, ".bin");
            missing.Clear();
        }
        if (missing.Count > 0)
            throw new FileNotFoundException("The CUE sheet names " + (missing.Count == 1 ? "a file that is not there: " : missing.Count + " files that are not there: ") +
                                            string.Join(", ", missing.Take(3)) + (missing.Count > 3 ? ", ..." : ""));

        // each track's sectors in its file, and its place on the disc
        long lba = 0;
        for (int i = 0; i < _tracks.Count; i++) {
            var a = _tracks[i];
            if (a.Index1 < 0) throw new InvalidDataException($"Track {a.Number} of the CUE sheet has no INDEX 01.");
            bool firstIn = i == 0 || _tracks[i - 1].File != a.File, lastIn = i + 1 == _tracks.Count || _tracks[i + 1].File != a.File;
            long length = files.Length(a.File);
            if (a.Data < 0) {
                using var w = files.Open(a.File);
                (a.Data, length) = WaveData(w, a);
            }
            a.Start = firstIn ? 0 : a.Index0 >= 0 ? a.Index0 : a.Index1;
            long end = lastIn ? length / SaturnDisc.Raw : _tracks[i + 1].Index0 >= 0 ? _tracks[i + 1].Index0 : _tracks[i + 1].Index1;
            a.Count = end - a.Start;
            if (a.Count <= a.Index1 - a.Start) throw new InvalidDataException($"Track {a.Number} of the image is empty: the image is incomplete.");
            a.Lba = lba + a.Pregap + (a.Index1 - a.Start);
            lba = a.Lba + a.Count - (a.Index1 - a.Start);
        }
        _data = _tracks.Where(x => !x.Audio).ToList();

        // a data sector's header says where it is on the disc: images made without the pregaps
        // (nothing in the file, nothing in the sheet) are put back in place
        var s = new byte[SaturnDisc.Raw];
        foreach (var d in _data) {
            if (!files.Peek(d.File, d.Data + d.Index1 * SaturnDisc.Raw, s) || !Edc.Sync(s, 0))
                throw new InvalidDataException($"Track {d.Number} of the image has no raw data sectors: the image is damaged or not of a CD.");
            long delta = Edc.Lba(s, 0) - d.Lba;
            if (delta == 0) continue;
            if (Math.Abs(delta) > 750) throw new InvalidDataException($"Track {d.Number} of the image is not where its sectors say: the image is damaged.");
            log($"The image leaves out {delta} empty sectors before track {d.Number}: put back.");
            foreach (var x in _tracks.Where(x => x.Number >= d.Number)) x.Lba += delta;
        }
        foreach (var a in _tracks.Where(x => x.Audio))
            Audio.Add(new FileAudio(a.Number, a.Count - (a.Index1 - a.Start), () => new RawFile(_files.Open(a.File), a.Data), a.Index1, a.Swap));
        Description = $"{cue}: {_data.Count} data tracks, {Audio.Count} audio tracks" + (files is ZipFiles ? " (in a ZIP)" : "");
    }

    static long Msf(string s)
    {
        var m = s.Split(':');
        return (long.Parse(m[0]) * 60 + long.Parse(m[1])) * 75 + long.Parse(m[2]);
    }

    static (long start, long length) WaveData(Stream s, Track t)
    {
        using var r = new BinaryReader(s, System.Text.Encoding.Latin1, true);
        string Tag() => System.Text.Encoding.Latin1.GetString(r.ReadBytes(4));
        if (Tag() != "RIFF") throw new InvalidDataException($"Track {t.Number}: not a WAV file.");
        r.ReadInt32();
        Tag();
        while (s.Position + 8 <= s.Length) {
            string tag = Tag();
            long n = r.ReadUInt32(), at = s.Position;
            if (tag == "fmt ") {
                int format = r.ReadInt16(), channels = r.ReadInt16(), rate = r.ReadInt32();
                r.ReadBytes(6);
                if (format != 1 && format != -2 || channels != 2 || rate != 44100 || r.ReadInt16() != 16)
                    throw new InvalidDataException($"Track {t.Number}: the WAV is not CD audio (44.1 kHz, 16-bit, stereo).");
            } else if (tag == "data") return (at, Math.Min(n, s.Length - at));
            s.Position = at + n + (n & 1);
        }
        throw new InvalidDataException($"Track {t.Number}: the WAV has no sound in it.");
    }

    RawFile Of(Track t) => t.Open ??= _data.FirstOrDefault(x => x.File == t.File && x.Open != null)?.Open ?? new RawFile(_files.Open(t.File), t.Data);

    public override void ReadRaw(long lba, int count, byte[] buf, int offset)
    {
        Array.Clear(buf, offset, count * SaturnDisc.Raw);        // what the image leaves out stays empty
        long end = lba + count;
        foreach (var d in _data) {
            long a = Math.Max(lba, d.First), b = Math.Min(end, d.First + d.Count);
            if (a >= b) continue;
            if (Of(d).Read(d.Start + a - d.First, (int)(b - a), buf, offset + (int)(a - lba) * SaturnDisc.Raw) != b - a)
                throw new EndOfStreamException("The disc image is cut short.");
        }
    }

    /// <summary>The track table as the image itself gives it.</summary>
    public List<DiscTrack> OwnLayout() => _tracks.Select(t => new DiscTrack {
        Number = t.Number, Audio = t.Audio, Fad = (int)(t.Lba + 150), Sectors = (int)(t.Count - (t.Index1 - t.Start)) }).ToList();

    public override List<DiscTrack> Layout(KnownDisc disc, Action<string> log)
    {
        var data = disc.Tracks.Where(t => !t.Audio).ToList();
        bool same = _data.Count == data.Count && _data.Zip(data).All(x => x.First.Lba == x.Second.Fad - 150);
        var last = _data[^1];
        if (!same) {
            log("WARNING: this pressing has the same programs as the disc the port was made from, but another layout: not tested.");
            return OwnLayout();
        }
        if (last.First + last.Count < disc.DataSectors - 150) throw new EndOfStreamException("The disc image is cut short.");
        return disc.Tracks;
    }

    public override void Dispose()
    {
        base.Dispose();
        foreach (var d in _data ?? new()) d.Open?.Dispose();
        _files.Dispose();
    }
}

/// <summary>One raw image of the whole disc without a CUE sheet (CloneCD's IMG, Alcohol's MDF):
/// the tracks are where the known disc has them.</summary>
public sealed class WholeImageSource : DiscSource
{
    readonly ImageFiles _files;
    readonly string _name;
    readonly int _stride;
    readonly long _sectors;
    readonly RawFile _f;

    public WholeImageSource(ImageFiles files, string name)
    {
        _files = files;
        _name = name;
        if (!files.Has(name)) throw new FileNotFoundException("File not found: " + name);
        var s = files.Open(name);
        try {
            var b = new byte[2448 + 16];
            s.ReadAtLeast(b, b.Length, false);
            if (!Edc.Sync(b, 0)) {
                s.Position = Math.Min(s.Length, 0x8000);
                s.ReadAtLeast(b, 6, false);
                throw new InvalidDataException(b.AsSpan(1, 5).SequenceEqual("CD001"u8)
                    ? "This image has only 2048 bytes per sector, like an ISO: the movies and the music are missing. " + Wanted
                    : "This is not a raw CD image. " + Wanted);
            }
            _stride = Edc.Sync(b, 2352) ? 2352 : Edc.Sync(b, 2448) ? 2448 : throw new InvalidDataException("This is not a raw CD image. " + Wanted);
            _sectors = s.Length / _stride;
            _f = new RawFile(s, 0, _stride);
        } catch { s.Dispose(); throw; }
        Description = $"{name}: a whole disc image, {_sectors} sectors";
    }

    public override void ReadRaw(long lba, int count, byte[] buf, int offset)
    {
        if (_f.Read(lba, count, buf, offset) != count) throw new EndOfStreamException("The disc image is cut short.");
    }

    public override List<DiscTrack> Layout(KnownDisc disc, Action<string> log)
    {
        var s = new byte[SaturnDisc.Raw];
        foreach (var t in disc.Tracks.Where(t => !t.Audio)) {
            if (_f.Read(t.Fad - 150, 1, s, 0) != 1) throw new EndOfStreamException(NoCue("only the first track is in it"));
            if (Edc.Lba(s, 0) != t.Fad - 150) throw new InvalidDataException(NoCue("its tracks are not where the disc has them"));
        }
        if (_sectors < disc.DataSectors - 150) throw new EndOfStreamException(NoCue("it is cut short"));
        foreach (var t in disc.Tracks.Where(t => t.Audio)) {
            long n = Math.Min(t.Sectors, _sectors - (t.Fad - 150));
            if (n > 0) Audio.Add(new FileAudio(t.Number, n, () => new RawFile(_files.Open(_name), 0, _stride), t.Fad - 150, false));
        }
        return disc.Tracks;
    }
    string NoCue(string why) => $"{_name} cannot be used without its CUE sheet: {why}.";

    public override void Dispose() { base.Dispose(); _f?.Dispose(); _files.Dispose(); }
}
