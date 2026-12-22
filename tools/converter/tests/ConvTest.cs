// ConvTest - the converter with odd, damaged and simulated discs, all made in memory from one good
// image (one BIN per track) of a supported disc:
//   dotnet run -c Release --project tools/converter/tests -- <disc.cue> [<folder for a whole conversion>]
using System.Security.Cryptography;
using System.Text;
using NightsConv;

const int Raw = 2352;
int failed = 0;
void Result(string name, bool ok, string more = "")
{
    if (!ok) failed++;
    Console.WriteLine($"{(ok ? "ok    " : "FAILED")} {name}{(more.Length > 0 ? ": " + more : "")}");
}
static string Md5(byte[] b) => Convert.ToHexString(MD5.HashData(b));

string cuePath = Path.GetFullPath(args[0]);
var real = new FolderFiles(Path.GetDirectoryName(cuePath));
var log = new List<string>();
using var good = new CueSource(real, Path.GetFileName(cuePath), log.Add);
var known = Converter.Identify(good, out _);
Console.WriteLine(known.Name);

// the whole disc in memory, as its sectors follow each other
var layout = good.OwnLayout();
int total = known.LeadOut - 150;
var disc = new byte[(long)total * Raw];
{
    long at = 0;
    foreach (var line in real.Lines(Path.GetFileName(cuePath)).Where(l => l.StartsWith("FILE"))) {
        using var s = real.Open(line.Split('"')[1]);
        s.ReadExactly(disc.AsSpan((int)at, (int)s.Length));
        at += s.Length;
    }
    Result("the image has the disc's length", at == disc.LongLength);
}
int dataSectors = known.DataSectors;
string dataMd5 = Md5(disc.AsSpan(0, dataSectors * Raw).ToArray());
int noCode = Enumerable.Range(0, dataSectors).Count(l => disc[(long)l * Raw + 15] == 2 && (disc[(long)l * Raw + 18] & 0x20) != 0 && BitConverter.ToUInt32(disc, l * Raw + 2348) == 0);
Console.WriteLine($"       sectors without a check code: {noCode} of {dataSectors}");
Result("data tracks", dataMd5.Equals(known.DataMd5, StringComparison.OrdinalIgnoreCase));
var pcmMd5 = known.Tracks.Where(t => t.Audio).ToDictionary(t => t.Number, t => Md5(disc.AsSpan((t.Fad - 150) * Raw, t.Sectors * Raw).ToArray()));

// data sectors that belong to a file (the gaps may be left out or empty)
var sd = new SaturnDisc(good);
var used = Enumerable.Range(0, dataSectors).Where(l => sd.Owner(l) != null).ToArray();

byte[] Part(int from, int to) => disc.AsSpan(from * Raw, (to - from) * Raw).ToArray();
string M(int s) => $"{s / 4500:00}:{s / 75 % 60:00}:{s % 75:00}";

// reads everything from a source and compares; exact: the gaps too
// what the games get of a sector: without the error correction bytes at its end (no check code covers them)
int Useful(int l) => disc[(long)l * Raw + 15] == 1 ? 2068 : (disc[(long)l * Raw + 18] & 0x20) == 0 ? 2076 : Raw;
string Compare(DiscSource src, bool exact)
{
    var k = Converter.Identify(src, out _);
    if (k != known) return "identified as " + k.Name;
    var toc = src.Layout(k, log.Add);
    if (!ReferenceEquals(toc, known.Tracks)) return "another layout";
    var b = new byte[dataSectors * Raw];
    for (int l = 0; l < dataSectors; l += 400) src.ReadRaw(l, Math.Min(400, dataSectors - l), b, l * Raw);
    if (exact ? Md5(b) != dataMd5 : used.Any(l => !b.AsSpan(l * Raw, Useful(l)).SequenceEqual(disc.AsSpan(l * Raw, Useful(l))))) return "data differs";
    foreach (var t in known.Tracks.Where(t => t.Audio)) {
        var a = src.Audio.First(a => a.Number == t.Number);
        if (a.Sectors != t.Sectors) return $"track {t.Number}: {a.Sectors} sectors";
        var pcm = new byte[t.Sectors * Raw];
        var part = new byte[333 * Raw];
        for (int at = 0; at < t.Sectors; ) {
            int n = a.Read(at, 333, part);
            if (n == 0) return $"track {t.Number}: ends at {at}";
            Buffer.BlockCopy(part, 0, pcm, at * Raw, n * Raw);
            at += n;
        }
        a.Dispose();
        if (Md5(pcm) != pcmMd5[t.Number]) return $"track {t.Number} differs";
    }
    return null;
}
void Good(string name, bool exact, Func<DiscSource> open)
{
    try { using var s = open(); string e = Compare(s, exact); Result(name, e == null, e ?? ""); }
    catch (Exception e) { Result(name, false, e.GetType().Name + " " + e.Message); }
}
void Bad(string name, string expect, Action run)
{
    try { run(); Result(name, false, "no error"); }
    catch (Exception e) { Result(name, e.Message.Contains(expect, StringComparison.OrdinalIgnoreCase), e.Message); }
}
string Kind(DiscTrack t) => t.Audio ? "AUDIO" : t.Number == 1 ? "MODE1/2352" : "MODE2/2352";

// ---- images ----------------------------------------------------------------------------------
string OneBin(string file, string kind = "BINARY")
{
    var c = new StringBuilder($"FILE \"{file}\" {kind}\n");
    foreach (var t in known.Tracks) {
        var prev = known.Tracks.FirstOrDefault(p => p.Number == t.Number - 1);
        c.Append($"  TRACK {t.Number:00} {Kind(t)}\n");
        if (prev != null) c.Append($"    INDEX 00 {M(prev.Fad - 150 + prev.Sectors)}\n");
        c.Append($"    INDEX 01 {M(t.Fad - 150)}\n");
    }
    return c.ToString();
}
Good("one BIN, INDEX 00", true, () => new CueSource(new Mem { ["d.cue"] = Mem.T(OneBin("d.bin")), ["d.bin"] = disc }, "d.cue", log.Add));
Good("one BIN renamed (the sheet names the old one)", true, () => new CueSource(new Mem { ["new.cue"] = Mem.T(OneBin("old.bin")), ["new.bin"] = disc }, "new.cue", log.Add));
var compact = new byte[known.Tracks.Sum(t => (long)t.Sectors) * Raw];
var starts = new Dictionary<int, int>();
{
    int at = 0;
    foreach (var t in known.Tracks) { starts[t.Number] = at; Buffer.BlockCopy(disc, (t.Fad - 150) * Raw, compact, at * Raw, t.Sectors * Raw); at += t.Sectors; }
}
foreach (bool told in new[] { true, false }) {
    var c = new StringBuilder("\uFEFFREM made without the gaps\r\nFILE d.bin BINARY\r\n");
    foreach (var t in known.Tracks) {
        c.Append($"TRACK {t.Number:00} {Kind(t)}\r\n");
        if (told && t.Number > 1) { var p = known.Tracks[t.Number - 2]; c.Append($"PREGAP {M(t.Fad - p.Fad - p.Sectors)}\r\n"); }
        c.Append($"INDEX 01 {M(starts[t.Number])}\r\n");
    }
    Good("one BIN without the gaps, " + (told ? "PREGAP in the sheet" : "not a word about it"), false,
        () => new CueSource(new Mem { ["d.cue"] = Mem.T(c.ToString()), ["d.bin"] = compact }, "d.cue", log.Add));
}
Good("IMG without a sheet", true, () => new WholeImageSource(new Mem { ["d.img"] = disc }, "d.img"));
{
    // 2448 bytes per sector (with subchannels): only the start and the data tracks are checked, to keep the memory low
    var m = new Mem();
    m.Add("d.mdf", new Stride(disc, 96));
    Good("MDF with subchannels", true, () => new WholeImageSource(m, "d.mdf"));
}
{
    // WAV tracks and big-endian BINs
    var m = new Mem();
    var c = new StringBuilder();
    foreach (var t in known.Tracks) {
        var b = Part(t.Fad - 150, t.Fad - 150 + t.Sectors);
        bool wav = t.Audio && t.Number % 2 == 0;
        if (wav) {
            var w = new MemoryStream();
            var o = new BinaryWriter(w);
            o.Write("RIFF"u8); o.Write(36 + 12 + b.Length); o.Write("WAVE"u8); o.Write("LIST"u8); o.Write(4); o.Write("INFO"u8); o.Write("fmt "u8); o.Write(16);
            o.Write((short)1); o.Write((short)2); o.Write(44100); o.Write(176400); o.Write((short)4); o.Write((short)16); o.Write("data"u8); o.Write(b.Length); o.Write(b);
            b = w.ToArray();
        } else if (t.Audio) for (int i = 0; i < b.Length; i += 2) (b[i], b[i + 1]) = (b[i + 1], b[i]);
        m[$"t{t.Number}"] = b;
        c.Append($"FILE \"sub\\t{t.Number}\" {(wav ? "WAVE" : t.Audio ? "MOTOROLA" : "BINARY")}\nTRACK {t.Number:00} {Kind(t)}\nINDEX 01 00:00:00\n");
    }
    m["d.cue"] = Mem.T(c.ToString());
    Good("WAV and MOTOROLA tracks, no gaps", false, () => new CueSource(m, "d.cue", log.Add));
}

// ---- refused ---------------------------------------------------------------------------------
void Convert_(byte[] image) { using var s = new CueSource(new Mem { ["d.cue"] = Mem.T(OneBin("d.bin")), ["d.bin"] = image }, "d.cue", log.Add); Whole(s); }
void Whole(DiscSource s) { string t = Path.Combine(Path.GetTempPath(), "convtest_" + Environment.ProcessId); try { new Converter { Log = log.Add }.One(s, t, default); } finally { if (Directory.Exists(t)) { Leftovers(t); Directory.Delete(t, true); } } }
void Leftovers(string t)
{
    var f = Directory.GetFiles(t, "*", SearchOption.AllDirectories).Select(Path.GetFileName).ToList();
    if (f.Any(x => x == "toc.txt" || x.EndsWith(".part"))) Result("nothing half-made is left", false, string.Join(" ", f));
}
void Changed(string name, string expect, int sector, int at, Action<byte[]> run)
{
    byte old = disc[(long)sector * Raw + at];
    disc[(long)sector * Raw + at] ^= 0x55;
    try { Bad(name, expect, () => run(disc)); } finally { disc[(long)sector * Raw + at] = old; }
}
string movie = known.Christmas ? "MVB.ADP" : "M10.ADP";
int In(string file) => used.First(l => sd.Owner(l) == file);
Changed("a damaged byte in a movie", "damaged: 1 sector does", In(movie) + 40, 900, Convert_);
Changed("a damaged byte in a program module", "were changed", In("PRG1M.PRS") + 1, 900, Convert_);
Changed("a damaged byte in 0NIGHTS", "not supported", In("0NIGHTS") + 9, 100, Convert_);
Changed("another game's header", "not a Sega Saturn disc", 0, 20, Convert_);
Bad("cut short in the movies", "incomplete", () => Convert_(Part(0, 60000)));
Bad("cut short in the music", "empty", () => Convert_(Part(0, 150000)));
Bad("IMG cut short in the music", "music track", () => { using var s = new WholeImageSource(new Mem { ["d.img"] = Part(0, 150000) }, "d.img"); Whole(s); });
Bad("only track 1's BIN", "only the first track", () => { using var s = new WholeImageSource(new Mem { ["t1.bin"] = Part(0, known.Tracks[0].Sectors) }, "t1.bin"); Whole(s); });
Bad("a BIN of the sheet missing", "not there: d.bin", () => new CueSource(new Mem { ["d.cue"] = Mem.T(OneBin("d.bin")) }, "d.cue", log.Add));
Bad("2048-byte sectors in the sheet", "2352", () => new CueSource(new Mem { ["d.cue"] = Mem.T("FILE d.iso BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00"), ["d.iso"] = new byte[9] }, "d.cue", log.Add));
{
    var iso = new byte[40 * 2048];
    for (int i = 0; i < 40; i++) Buffer.BlockCopy(disc, i * Raw + 16, iso, i * 2048, 2048);
    Bad("an ISO called .bin", "2048", () => new WholeImageSource(new Mem { ["d.bin"] = iso }, "d.bin"));
}
Bad("an audio CD's sheet", "not a Saturn disc", () => new CueSource(new Mem { ["d.cue"] = Mem.T("FILE d.bin BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00"), ["d.bin"] = Part(0, 9) }, "d.cue", log.Add));
Bad("an .iso", "movies", () => { string f = Path.GetTempFileName(), i = Path.ChangeExtension(f, ".iso"); File.Move(f, i); try { DiscSource.Open(i, log.Add); } finally { File.Delete(i); } });

// ---- a drive ---------------------------------------------------------------------------------
Good("drive", false, () => new DriveSource(new Drive(disc, known), "X:", log.Add));
{
    var d = new Drive(disc, known) { Flaky = 40 };
    var s = new DriveSource(d, "X:", log.Add);
    Good("drive with passing errors (refused reads, wrong data)", false, () => s);
    Result("  it met errors and read again", d.Errors > 100 && s.Retried > 20, $"{d.Errors} errors, {s.Retried} data sectors read again");
}
Good("drive that cannot read the gaps", false, () => new DriveSource(new Drive(disc, known) { NoGaps = true }, "X:", log.Add));
Bad("drive: a scratch in a movie", "could not be read at sector", () => { using var s = new DriveSource(new Drive(disc, known) { Dead = In(movie) + 40 }, "X:", log.Add); Whole(s); });
{
    int track = known.Tracks[4].Fad - 150 + 10;
    log.Clear();
    using var s = new DriveSource(new Drive(disc, known) { Dead = track }, "X:", log.Add);
    s.Layout(known, log.Add);
    var b = new byte[Raw * 20];
    int n = s.Audio.First(a => a.Number == 5).Read(0, 20, b);
    Result("drive: a scratch in the music", n == 20 && b.AsSpan(10 * Raw, Raw).IndexOfAnyExcept((byte)0) < 0 && b.AsSpan(11 * Raw, Raw).SequenceEqual(disc.AsSpan((track + 1) * Raw, Raw)) && log.Any(l => l.Contains("WARNING")), log.LastOrDefault() ?? "");
}
Bad("drive: an audio CD", "not a Saturn disc", () => new DriveSource(new Drive(disc, known) { AudioCd = true }, "X:", log.Add));

// ---- a whole conversion from the drive -------------------------------------------------------
if (args.Length > 1) {
    using var s = new DriveSource(new Drive(disc, known) { Flaky = 2000, NoGaps = true }, "X:", log.Add);
    new Converter { Log = Console.WriteLine }.One(s, args[1], default);
}
Console.WriteLine(failed == 0 ? "all good" : failed + " FAILED");
return failed == 0 ? 0 : 1;

// ----------------------------------------------------------------------------------------------
sealed class Mem : ImageFiles
{
    readonly Dictionary<string, Func<Stream>> _f = new(StringComparer.OrdinalIgnoreCase);
    public byte[] this[string name] { set { _f[name] = () => new MemoryStream(value, false); Real[name] = name; } }
    public void Add(string name, Stride s) { _f[name] = () => new Stride(s); Real[name] = name; }
    public static byte[] T(string s) => Encoding.UTF8.GetBytes(s);
    public override long Length(string name) { using var s = Open(name); return s.Length; }
    public override Stream Open(string name) => _f[At(name)]();
}

/// <summary>The disc with extra bytes after each sector.</summary>
sealed class Stride : Stream
{
    readonly byte[] _d;
    readonly int _x;
    public Stride(byte[] d, int extra) { _d = d; _x = extra; }
    public Stride(Stride s) { _d = s._d; _x = s._x; }
    public override long Length => _d.LongLength / 2352 * (2352 + _x);
    public override long Position { get; set; }
    public override int Read(byte[] b, int o, int n)
    {
        int done = 0;
        while (done < n && Position < Length) {
            long s = Position / (2352 + _x);
            int i = (int)(Position % (2352 + _x)), k = Math.Min(n - done, (i < 2352 ? 2352 : 2352 + _x) - i);
            if (i < 2352) Buffer.BlockCopy(_d, (int)(s * 2352 + i), b, o + done, k); else Array.Fill(b, (byte)0xEE, o + done, k);
            done += k;
            Position += k;
        }
        return done;
    }
    public override bool CanRead => true;
    public override bool CanSeek => true;
    public override bool CanWrite => false;
    public override void Flush() { }
    public override long Seek(long o, SeekOrigin w) => throw new NotSupportedException();
    public override void SetLength(long v) => throw new NotSupportedException();
    public override void Write(byte[] b, int o, int n) => throw new NotSupportedException();
}

sealed class Drive : ICdDevice
{
    readonly byte[] _d;
    readonly KnownDisc _k;
    readonly Random _r = new(1);
    public int Flaky, Dead = -1, Errors;       // Flaky: one read in so many goes wrong
    public bool NoGaps, AudioCd;
    public Drive(byte[] d, KnownDisc k) { _d = d; _k = k; }
    public List<(int number, bool audio, long lba)> Toc() =>
        _k.Tracks.Select(t => (t.Number, t.Audio || AudioCd, (long)t.Fad - 150)).Append((0xAA, true, (long)_k.LeadOut - 150)).ToList();
    public void Read(long lba, int count, byte[] buf, int offset)
    {
        if (count < 1 || count > CdDrive.MaxSectors) throw new InvalidOperationException("count " + count);
        if (Dead >= lba && Dead < lba + count) throw new IOException("sense 3/11/00");
        if (NoGaps) for (long l = lba; l < lba + count; l++) {
            var t = _k.Tracks.FirstOrDefault(t => l >= t.Fad - 150 && l < t.Fad - 150 + t.Sectors);
            if (t == null || !t.Audio && t.Number == 2 && l >= t.Fad - 150 + t.Sectors - 150) throw new IOException("sense 5/64/00");
        }
        bool wrong = Flaky > 0 && _r.Next(Flaky) == 0;
        // wrong audio data cannot be noticed (no check code): there only refusals
        if (wrong && (_r.Next(2) == 0 || lba >= _k.DataSectors)) { Errors++; throw new IOException("sense 3/02/00"); }
        Buffer.BlockCopy(_d, (int)(lba * 2352), buf, offset, count * 2352);
        if (wrong) { Errors++; buf[offset + _r.Next(count * 2352)] ^= 0x10; }
    }
    public void Dispose() { }
}
