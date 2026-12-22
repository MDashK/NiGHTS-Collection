// SaturnDisc.cs - what is on the disc: the Saturn header, the ISO 9660 files of the data tracks,
// the sectors' error detection code, and the games' PRS compression.
using System.Security.Cryptography;
using System.Text;

namespace NightsConv;

/// <summary>Raw sectors (2352 bytes) of the data tracks, by LBA.</summary>
public interface IRawSectors
{
    /// <summary>Reads count sectors from lba into buf at offset; throws when it cannot.</summary>
    void ReadRaw(long lba, int count, byte[] buf, int offset);
}

public sealed class SaturnDisc
{
    public const int Raw = 2352;
    readonly IRawSectors _src;
    readonly Dictionary<string, (long lba, long size)> _files = new(StringComparer.OrdinalIgnoreCase);

    public string Maker, Product, Version, Date, Region, Title;
    long _dirEnd;

    public SaturnDisc(IRawSectors src)
    {
        _src = src;
        var ip = User(0);
        if (Encoding.ASCII.GetString(ip, 0, 16) != "SEGA SEGASATURN ")
            throw new InvalidDataException("This is not a Sega Saturn disc.");
        string S(int at, int n) => Encoding.ASCII.GetString(ip, at, n).Trim();
        Maker = S(16, 16); Product = S(32, 10); Version = S(42, 6); Date = S(48, 8); Region = S(64, 16); Title = S(96, 112);

        var pvd = User(16);
        if (Encoding.ASCII.GetString(pvd, 1, 5) != "CD001") throw new InvalidDataException("No ISO 9660 file system on the disc.");
        // the games keep every file in the root directory
        long lba = BitConverter.ToUInt32(pvd, 156 + 2), size = BitConverter.ToUInt32(pvd, 156 + 10);
        if (size > 1 << 20) throw new InvalidDataException("The disc's directory is damaged.");
        _dirEnd = lba + (size + 2047) / 2048;
        for (long s = 0; s < (size + 2047) / 2048; s++) {
            var d = User(lba + s);
            for (int i = 0; i + 33 < 2048 && d[i] != 0; i += d[i]) {
                int nl = d[i + 32];
                if (i + 33 + nl > 2048) break;
                if ((d[i + 25] & 2) != 0) continue;
                string name = Encoding.Latin1.GetString(d, i + 33, nl);
                int semi = name.IndexOf(';');
                if (semi >= 0) name = name[..semi];
                _files[name.TrimEnd('.')] = (BitConverter.ToUInt32(d, i + 2), BitConverter.ToUInt32(d, i + 10));
            }
        }
    }

    byte[] User(long lba)
    {
        var raw = new byte[Raw];
        _src.ReadRaw(lba, 1, raw, 0);
        return raw.AsSpan(raw[15] == 2 ? 24 : 16, 2048).ToArray();
    }

    public bool Has(string name) => _files.ContainsKey(name);

    /// <summary>What a sector belongs to: a file, the disc's header or directory; null when nothing uses it.</summary>
    public string Owner(long lba)
    {
        if (lba < _dirEnd) return "the disc's directory";
        foreach (var (name, f) in _files)
            if (lba >= f.lba && lba < f.lba + (f.size + 2047) / 2048) return name;
        return null;
    }

    /// <summary>A file of plain 2048-byte sectors (the programs, the sound banks; not the movies).</summary>
    public byte[] Read(string name)
    {
        var (lba, size) = _files.TryGetValue(name, out var f) ? f : throw new FileNotFoundException(name + " is not on the disc.");
        if (size > 16 << 20) throw new InvalidDataException(name + ": wrong size on the disc.");
        var data = new byte[size];
        var raw = new byte[Raw * 16];
        for (long done = 0; done < size; ) {
            int n = (int)Math.Min(16, (size - done + 2047) / 2048);
            _src.ReadRaw(lba + done / 2048, n, raw, 0);
            for (int i = 0; i < n; i++) {
                int len = (int)Math.Min(2048, size - done);
                Buffer.BlockCopy(raw, i * Raw + (raw[i * Raw + 15] == 2 ? 24 : 16), data, (int)done, len);
                done += len;
            }
        }
        return data;
    }

    /// <summary>The disc in KnownDisc.All with the same program files, or null.</summary>
    public KnownDisc Identify(out string mainMd5)
    {
        mainMd5 = null;
        if (!Has("0NIGHTS")) return null;
        var main = Read("0NIGHTS");
        string md5 = mainMd5 = Convert.ToHexString(MD5.HashData(main)).ToLowerInvariant();
        var k = KnownDisc.All.FirstOrDefault(d => d.MainMd5 == md5);
        if (k == null) return null;
        using var h = IncrementalHash.CreateHash(HashAlgorithmName.MD5);
        h.AppendData(main);
        foreach (var m in k.Modules.Split(' ')) h.AppendData(Read(m + ".PRS"));
        return Convert.ToHexString(h.GetHashAndReset()).Equals(k.CodeMd5, StringComparison.OrdinalIgnoreCase) ? k : null;
    }
}

/// <summary>The error detection code of a raw data sector.</summary>
public static class Edc
{
    static readonly uint[] T = Table();
    static uint[] Table()
    {
        var t = new uint[256];
        for (uint i = 0; i < 256; i++) {
            uint v = i;
            for (int b = 0; b < 8; b++) v = (v >> 1) ^ ((v & 1) != 0 ? 0xD8018001u : 0);
            t[i] = v;
        }
        return t;
    }
    static bool Check(byte[] s, int o, int from, int to)
    {
        uint v = 0;
        for (int i = o + from; i < o + to; i++) v = (v >> 8) ^ T[(byte)(v ^ s[i])];
        return v == BitConverter.ToUInt32(s, o + to);
    }
    /// <summary>The sector at offset o of s has its sync, a known mode and matching data.</summary>
    public static bool Good(byte[] s, int o)
    {
        if (!Sync(s, o)) return false;
        switch (s[o + 15]) {
        case 1: return Check(s, o, 0, 2064);
        case 2:
            if ((s[o + 18] & 0x20) == 0) return Check(s, o, 16, 2072);
            return BitConverter.ToUInt32(s, o + 2348) == 0 || Check(s, o, 16, 2348);   // form 2: the code is optional
        default: return false;
        }
    }
    public static bool Sync(byte[] s, int o)
    {
        if (s[o] != 0 || s[o + 11] != 0) return false;
        for (int i = 1; i < 11; i++) if (s[o + i] != 0xFF) return false;
        return true;
    }
    /// <summary>The LBA a raw data sector says it has (its header), or -1.</summary>
    public static long Lba(byte[] s, int o)
    {
        if (!Sync(s, o)) return -1;
        int B(int at) => (s[o + at] >> 4) * 10 + (s[o + at] & 15);
        return (B(12) * 60 + B(13)) * 75 + B(14) - 150;
    }
}

/// <summary>Sonic Team's PRS compression, as the games' .PRS files have it.</summary>
public static class Prs
{
    public static byte[] Unpack(byte[] src)
    {
        var o = new List<byte>(src.Length * 3);
        int pos = 0, bits = 0, nbits = 0;
        int Bit()
        {
            if (nbits == 0) { bits = src[pos++]; nbits = 8; }
            int b = bits & 1;
            bits >>= 1;
            nbits--;
            return b;
        }
        for (;;) {
            if (Bit() != 0) { o.Add(src[pos++]); continue; }
            int size, off;
            if (Bit() != 0) {
                int w = src[pos] | src[pos + 1] << 8;
                pos += 2;
                if (w == 0) return o.ToArray();
                size = w & 7;
                off = (w >> 3) - 0x2000;
                size = size == 0 ? src[pos++] + 1 : size + 2;
            } else {
                size = Bit() << 1;
                size = (size | Bit()) + 2;
                off = src[pos++] - 0x100;
            }
            int from = o.Count + off;
            if (from < 0) throw new InvalidDataException("A PRS file is damaged.");
            for (int i = 0; i < size; i++) o.Add(o[from + i]);
        }
    }
}
