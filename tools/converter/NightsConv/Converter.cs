// Converter.cs - makes a game's folder for the Vita from its disc:
//   <output>\data\NightsCollection\<id>\
//     data.img       the two data tracks as raw sectors (2352 bytes), from the disc's first sector
//     toc.txt        the track table (written last: the folder is complete when it is there)
//     files\0NIGHTS  the main program (the port checks it, its code is in the VPK)
//     cd\trackNN.ogg the CD audio, OGG Vorbis quality 5, each with the track's exact length
//     sfx\*.wav      the launcher's two sounds, played by the game's own sound driver
using System.Collections.Concurrent;
using System.Security.Cryptography;

namespace NightsConv;

public sealed class Converter
{
    public const string Folder = @"data\NightsCollection";
    const int Raw = SaturnDisc.Raw;

    public Action<string> Log = _ => { };
    /// <summary>0..1000 and what is being done.</summary>
    public Action<int, string> Progress = (_, _) => { };

    long _work, _done;
    void Did(long sectors, string what)
    {
        long d = Interlocked.Add(ref _done, sectors);
        Progress((int)Math.Clamp(d * 1000 / Math.Max(_work, 1), 0, 1000), what);
    }

    public static string GameDir(string output, KnownDisc d) => Path.Combine(output, Folder, d.Id);

    /// <summary>Which of the supported discs this is. Throws with the reason when it is none of them.</summary>
    public static KnownDisc Identify(DiscSource src, out SaturnDisc disc)
    {
        disc = new SaturnDisc(src);
        var known = disc.Identify(out string md5);
        if (known != null) return known;
        string what = $"{disc.Title} ({disc.Product} {disc.Version}, {disc.Date}, region {disc.Region})";
        if (md5 == null) throw new InvalidDataException("This is another game: " + what + ".");
        if (KnownDisc.All.Any(k => k.MainMd5 == md5))
            throw new InvalidDataException("The programs on this disc were changed (a patched or a damaged image): " + what + ". The original disc is needed.");
        throw new InvalidDataException("This release of the game is not supported: " + what + ". The port was made from the European and the USA discs, and works only with those.");
    }

    /// <summary>Converts the discs, one after the other. Returns the games made.</summary>
    public List<KnownDisc> Run(IReadOnlyList<string> inputs, string output, CancellationToken cancel)
    {
        Directory.CreateDirectory(output);
        var jobs = new List<(string input, KnownDisc disc)>();
        foreach (var input in inputs) {
            using var src = DiscSource.Open(input, _ => { }, output);
            var k = Identify(src, out _);
            if (jobs.Any(j => j.disc == k)) throw new InvalidDataException("Both inputs are the same disc: " + k.Name + ".");
            jobs.Add((input, k));
        }
        CheckSpace(jobs, output);
        _done = 0;
        _work = jobs.Sum(j => (long)j.disc.DataSectors + j.disc.Tracks.Where(t => t.Audio).Sum(t => t.Sectors));
        foreach (var (input, k) in jobs) {
            cancel.ThrowIfCancellationRequested();
            Log($"{k.Name}");
            using var src = DiscSource.Open(input, s => Log("  " + s), output);
            Log("  Source: " + src.Description);
            One(src, output, cancel);
        }
        WriteReadme(output);
        Progress(1000, "Done");
        return jobs.Select(j => j.disc).ToList();
    }

    static void CheckSpace(List<(string input, KnownDisc disc)> jobs, string output)
    {
        long need = 32L << 20, unpacked = 0;
        foreach (var (input, k) in jobs) {
            need += (long)k.DataSectors * Raw + k.Tracks.Where(t => t.Audio).Sum(t => (long)t.Sectors) * Raw / 7;
            if (input.EndsWith(".zip", StringComparison.OrdinalIgnoreCase)) unpacked = Math.Max(unpacked, (long)k.LeadOut * Raw);
        }
        need += unpacked;
        try {
            var d = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(output)));
            if (d.AvailableFreeSpace < need)
                throw new InvalidDataException($"Not enough free space on {d.Name}: {need >> 20} MB are needed, {d.AvailableFreeSpace >> 20} MB are free.");
        } catch (ArgumentException) { }          // a network folder: not known
    }

    /// <summary>One disc, from an open source.</summary>
    public void One(DiscSource src, string output, CancellationToken cancel)
    {
        var known = Identify(src, out var disc);
        var toc = src.Layout(known, s => Log("  " + s));
        foreach (var t in toc.Where(t => t.Audio)) {
            var a = src.Audio.FirstOrDefault(a => a.Number == t.Number) ??
                throw new InvalidDataException($"The image has no music track {t.Number}: it is incomplete.");
            if (a.Sectors < t.Sectors - 150)
                throw new InvalidDataException($"Music track {t.Number} of the image is cut short ({a.Sectors} of {t.Sectors} sectors).");
        }
        string dir = GameDir(output, known);
        foreach (var d in new[] { "files", "cd", "sfx" }) Directory.CreateDirectory(Path.Combine(dir, d));
        File.Delete(Path.Combine(dir, "toc.txt"));                 // an old one: not complete from here on

        Log("  Data tracks...");
        Data(src, disc, known, toc, Path.Combine(dir, "data.img"), cancel);
        Save(Path.Combine(dir, "files", "0NIGHTS"), disc.Read("0NIGHTS"));
        Sounds(disc, Path.Combine(dir, "sfx"));
        Music(src, known, toc, Path.Combine(dir, "cd"), cancel);

        var table = new System.Text.StringBuilder();
        foreach (var k in toc) table.Append($"{k.Number} {(k.Audio ? "audio" : "data")} {k.Fad} {k.Sectors}\n");
        table.Append($"end {(ReferenceEquals(toc, known.Tracks) ? known.LeadOut : toc[^1].Fad + toc[^1].Sectors)}\n");
        Save(Path.Combine(dir, "toc.txt"), System.Text.Encoding.ASCII.GetBytes(table.ToString()));
        long size = new DirectoryInfo(dir).EnumerateFiles("*", SearchOption.AllDirectories).Sum(f => f.Length);
        Log($"  Ready: {dir} ({size / 1048576.0:0} MB)");
    }

    static void Save(string path, byte[] data)
    {
        File.WriteAllBytes(path + ".part", data);
        File.Move(path + ".part", path, true);
    }

    // ---- data tracks ---------------------------------------------------------------------------
    void Data(DiscSource src, SaturnDisc disc, KnownDisc known, List<DiscTrack> toc, string path, CancellationToken cancel)
    {
        var last = toc.Last(t => !t.Audio);
        int total = last.Fad - 150 + last.Sectors;
        const int Step = 512;
        var buf = new byte[Step * Raw];
        using var md5 = IncrementalHash.CreateHash(HashAlgorithmName.MD5);
        int bad = 0;
        var where = new SortedSet<string>();
        try {
            using (var o = new FileStream(path + ".part", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20)) {
                for (int lba = 0; lba < total; lba += Step) {
                    cancel.ThrowIfCancellationRequested();
                    int n = Math.Min(Step, total - lba);
                    src.ReadRaw(lba, n, buf, 0);
                    for (int i = 0; i < n; i++) {
                        if (Edc.Good(buf, i * Raw) && Edc.Lba(buf, i * Raw) == lba + i) continue;
                        string owner = disc.Owner(lba + i);
                        if (owner == null) continue;             // between the files and the tracks: never read
                        bad++;
                        where.Add(owner);
                    }
                    md5.AppendData(buf, 0, n * Raw);
                    o.Write(buf, 0, n * Raw);
                    Did(n, $"{known.Name}: data tracks, {(long)(lba + n) * Raw >> 20} of {(long)total * Raw >> 20} MB");
                }
            }
            if (bad > 0)
                throw new InvalidDataException($"The disc image is damaged: {bad} {(bad == 1 ? "sector does not match its check code" : "sectors do not match their check codes")}, in " +
                    string.Join(", ", where.Take(6)) + (where.Count > 6 ? ", ..." : "") + ". Make the image again.");
            File.Move(path + ".part", path, true);
        } catch { File.Delete(path + ".part"); throw; }
        if (Convert.ToHexString(md5.GetHashAndReset()).Equals(known.DataMd5, StringComparison.OrdinalIgnoreCase))
            Log("  Data tracks: identical to the disc the port was made from.");
        else
            Log("  Data tracks: every sector of the games' files matches its check code.");
        if (src is DriveSource { Retried: > 0 } d) Log($"  Sectors read more than once: {d.Retried}; all good in the end.");
    }

    // ---- music ---------------------------------------------------------------------------------
    void Music(DiscSource src, KnownDisc known, List<DiscTrack> toc, string dir, CancellationToken cancel)
    {
        var tracks = toc.Where(t => t.Audio).ToList();
        Log($"  {tracks.Count} music tracks...");
        using var stop = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        try {
            Parallel.ForEach(Partitioner.Create(tracks, EnumerablePartitionerOptions.NoBuffering),
                new ParallelOptions { MaxDegreeOfParallelism = Math.Clamp(Environment.ProcessorCount - 1, 1, 4), CancellationToken = stop.Token },
                t => {
                    try { Track(src.Audio.First(a => a.Number == t.Number), t, known, Path.Combine(dir, $"track{t.Number:00}.ogg"), stop.Token); }
                    catch { stop.Cancel(); throw; }
                });
        } catch (Exception e) when (e is AggregateException or OperationCanceledException) {
            cancel.ThrowIfCancellationRequested();
            if (e is AggregateException all) {
                var first = all.Flatten().InnerExceptions.FirstOrDefault(x => x is not OperationCanceledException);
                if (first != null) throw new IOException(first.Message, first);
            }
            throw;
        }
    }

    void Track(AudioTrack a, DiscTrack t, KnownDisc known, string path, CancellationToken cancel)
    {
        const int Step = 150;
        string what = $"{known.Name}: music, track {t.Number}";
        try {
            using (a)
            using (var ogg = new Native.OggWriter(path + ".part", 0.5f, 0x4E690000 + t.Number)) {
                var buf = new byte[Step * Raw];
                for (int at = 0; at < t.Sectors; ) {
                    cancel.ThrowIfCancellationRequested();
                    int n = Math.Min(Step, t.Sectors - at), got = a.Read(at, n, buf);
                    if (got < n) Array.Clear(buf, got * Raw, (n - got) * Raw);   // exact length: the music loops by position
                    ogg.Write(buf, n * Raw);
                    at += n;
                    Did(n, what);
                }
                ogg.Finish();
            }
            File.Move(path + ".part", path, true);
        } catch { File.Delete(path + ".part"); throw; }
    }

    // ---- the launcher's sounds -----------------------------------------------------------------
    /// <summary>The game's cursor sound and the one of starting a dream, as its sound driver plays them.</summary>
    void Sounds(SaturnDisc disc, string dir)
    {
        try {
            string file = new[] { "TTLSND.PRS", "TTLXSND.PRS" }.First(disc.Has);     // NiGHTS, Christmas NiGHTS
            byte[] driver = disc.Read("SDDRVS.TSK"), bank = Prs.Unpack(disc.Read(file));
            foreach (var (name, number, seconds) in new[] { ("move.wav", 6, 1.5), ("select.wav", 2, 1.1) }) {
                var pcm = Native.Sound(driver, bank, 1, number, (int)(44100 * seconds)) ?? throw new InvalidDataException("the sound driver does not answer");
                Save(Path.Combine(dir, name), Wave(Cut(pcm)));
            }
            Log("  Menu sounds: made from the game's sound data.");
        } catch (Exception e) when (e is not OperationCanceledException) {
            Log("  WARNING: no menu sounds for the launcher (" + e.Message + "). The game itself is not affected.");
        }
    }

    /// <summary>From 2 ms before the sound to where it has died away (-60 dB), a 40 ms fade, peak at -6 dB.</summary>
    static short[] Cut(short[] pcm)
    {
        int frames = pcm.Length / 2;
        int Level(int i) => Math.Max(Math.Abs((int)pcm[2 * i]), Math.Abs((int)pcm[2 * i + 1]));
        int peak = 0, first = -1;
        for (int i = 0; i < frames; i++) {
            int l = Level(i);
            if (first < 0 && l >= 32) first = i;
            peak = Math.Max(peak, l);
        }
        if (first < 0) throw new InvalidDataException("the sound driver plays nothing");
        double floor = Math.Max(peak / 1000.0, 8), gain = Math.Min(16383.5 / peak, 4);
        int end = frames;
        while (Level(end - 1) < floor) end--;
        int start = Math.Max(0, first - 88), fade = 44100 * 40 / 1000;
        var o = new short[(end - start) * 2];
        for (int i = start; i < end; i++) {
            double g = gain * Math.Min(1.0, (end - i) / (double)fade);
            for (int c = 0; c < 2; c++) o[(i - start) * 2 + c] = (short)Math.Round(pcm[2 * i + c] * g);
        }
        return o;
    }

    static byte[] Wave(short[] pcm)
    {
        var m = new MemoryStream();
        using var w = new BinaryWriter(m);
        int n = pcm.Length * 2;
        w.Write("RIFF"u8); w.Write(36 + n); w.Write("WAVEfmt "u8); w.Write(16);
        w.Write((short)1); w.Write((short)2); w.Write(44100); w.Write(44100 * 4); w.Write((short)4); w.Write((short)16);
        w.Write("data"u8); w.Write(n);
        foreach (short s in pcm) w.Write(s);
        w.Flush();
        return m.ToArray();
    }

    // ---- README.txt ----------------------------------------------------------------------------
    static void WriteReadme(string output)
    {
        var made = KnownDisc.All.Where(k => File.Exists(Path.Combine(GameDir(output, k), "toc.txt"))).ToList();
        File.WriteAllText(Path.Combine(output, "README.txt"), string.Join("\r\n", new[] {
            "NiGHTS Collection for the PS Vita - game data",
            "=============================================",
            "",
            "Made by NightsConv from your own discs:",
        }.Concat(made.Select(k => $"  data\\NightsCollection\\{k.Id,-8} {k.Name}, {k.Hz} Hz")).Concat(new[] {
            "",
            "What to do with it:",
            "  1. Install NightsCollection.vpk on the Vita with VitaShell. It needs libshacccg.suprx",
            "     (ShaRKBR33D installs it when it is missing).",
            "  2. Copy the \"data\" folder to ux0: on the Vita (VitaShell: USB or FTP). The files must end",
            "     up in ux0:data/NightsCollection/, for example",
            $"     ux0:data/NightsCollection/{made.FirstOrDefault()?.Id ?? "nights"}/data.img",
            "  3. Start NiGHTS Collection and choose the game. The first start takes a minute or two.",
            "",
            "One game is enough: the other then says that its data was not found.",
            "With both the European and the USA disc of a game, the USA one is played; to choose, change",
            "nights_version or xmas_version (europe / usa) in ux0:data/NightsCollection/config.txt.",
            "",
            "These files come from your discs. Do not share them.",
            "",
        })));
    }
}
