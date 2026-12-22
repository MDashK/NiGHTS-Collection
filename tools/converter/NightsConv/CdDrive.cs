// CdDrive.cs - the disc in a CD drive: whole raw sectors with the drive's READ CD command (the games'
// second track is Mode 2 with sound and picture sectors, which a file copy does not give).
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace NightsConv;

public interface ICdDevice : IDisposable
{
    /// <summary>The tracks (number, audio, first sector) and, last, the lead-out (number 0xAA).</summary>
    List<(int number, bool audio, long lba)> Toc();
    /// <summary>Reads count raw sectors (2352 bytes each); throws IOException when the drive cannot.</summary>
    void Read(long lba, int count, byte[] buf, int offset);
}

public sealed unsafe class CdDrive : ICdDevice
{
    const uint IOCTL_CDROM_READ_TOC = 0x00024000, IOCTL_SCSI_PASS_THROUGH_DIRECT = 0x0004D014;
    public const int MaxSectors = 16;           // 37 KB a request: every drive and adapter takes that
    readonly SafeFileHandle _h;
    internal readonly byte* _buf;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, void* inBuf, int inSize, void* outBuf, int outSize, out int ret, IntPtr ov);

    [StructLayout(LayoutKind.Sequential)]
    struct PassThrough                          // SCSI_PASS_THROUGH_DIRECT, then the sense data
    {
        public ushort Length;
        public byte ScsiStatus, PathId, TargetId, Lun, CdbLength, SenseLength, DataIn;
        public uint TransferLength, TimeOut;
        public void* Buffer;
        public uint SenseOffset;
        public fixed byte Cdb[16];
        public uint Fill;
        public fixed byte Sense[32];
    }

    public CdDrive(string letter)   // "D:"
    {
        const uint ReadWrite = 0xC0000000;
        _h = CreateFile(@"\\.\" + letter, ReadWrite, 3, IntPtr.Zero, 3 /* OPEN_EXISTING */, 0, IntPtr.Zero);
        if (_h.IsInvalid) {
            int e = Marshal.GetLastWin32Error();
            if (e == 5) throw new IOException($"Windows does not let this program read the drive {letter} directly. Start it again as administrator.");
            throw new IOException($"Cannot open the CD drive {letter} (error {e}).");
        }
        _buf = (byte*)NativeMemory.AlignedAlloc(MaxSectors * SaturnDisc.Raw, 4096);
    }

    public List<(int number, bool audio, long lba)> Toc()
    {
        var toc = new byte[804];
        fixed (byte* p = toc)
            if (!DeviceIoControl(_h, IOCTL_CDROM_READ_TOC, null, 0, p, toc.Length, out _, IntPtr.Zero)) {
                int e = Marshal.GetLastWin32Error();
                throw new IOException(e == 21 ? "There is no disc in the drive." : $"The disc's table of contents could not be read (error {e}).");
            }
        var list = new List<(int, bool, long)>();
        for (int i = 0; i <= toc[3] - toc[2] + 1; i++) {     // the entry after the last track is the lead-out
            int o = 4 + i * 8;
            list.Add((toc[o + 2], (toc[o + 1] & 4) == 0, (toc[o + 5] * 60L + toc[o + 6]) * 75 + toc[o + 7] - 150));
        }
        return list;
    }

    public void Read(long lba, int count, byte[] buf, int offset)
    {
        Span<byte> cdb = stackalloc byte[12];
        for (int done = 0; done < count; ) {
            int n = Math.Min(MaxSectors, count - done);
            uint at = (uint)(lba + done);
            cdb.Clear();
            cdb[0] = 0xBE;                       // READ CD, any kind of sector
            cdb[2] = (byte)(at >> 24); cdb[3] = (byte)(at >> 16); cdb[4] = (byte)(at >> 8); cdb[5] = (byte)at;
            cdb[8] = (byte)n;
            cdb[9] = 0xF8;                       // sync, headers, data, error correction: all 2352 bytes
            Command(cdb, n * SaturnDisc.Raw, $"sector {at}");
            new ReadOnlySpan<byte>(_buf, n * SaturnDisc.Raw).CopyTo(buf.AsSpan(offset + done * SaturnDisc.Raw));
            done += n;
        }
    }

    internal void Command(ReadOnlySpan<byte> cdb, int bytes, string what)
    {
        PassThrough p = default;
        p.Length = (ushort)(int)Marshal.OffsetOf<PassThrough>(nameof(PassThrough.Sense));   // 56 on x64
        p.CdbLength = (byte)cdb.Length;
        p.SenseLength = 32;
        p.DataIn = 1;
        p.TransferLength = (uint)bytes;
        p.TimeOut = 30;
        p.Buffer = _buf;
        p.SenseOffset = (uint)(int)Marshal.OffsetOf<PassThrough>(nameof(PassThrough.Sense));
        for (int i = 0; i < cdb.Length; i++) p.Cdb[i] = cdb[i];
        if (!DeviceIoControl(_h, IOCTL_SCSI_PASS_THROUGH_DIRECT, &p, sizeof(PassThrough), &p, sizeof(PassThrough), out _, IntPtr.Zero))
            throw new IOException($"The drive did not take the command for {what} (error {Marshal.GetLastWin32Error()}).");
        int key = p.Sense[2] & 15;
        if (p.ScsiStatus != 0 && (key == 0 || key == 5 && p.Sense[12] == 0x20))
            throw new NotSupportedException("This drive cannot read whole CD sectors (virtual drives cannot either). Use another drive, or a BIN/CUE of the disc.");
        if (p.ScsiStatus != 0)
            throw new IOException($"The drive could not read {what} (sense {key:X}/{p.Sense[12]:X2}/{p.Sense[13]:X2}).");
        if (p.TransferLength != (uint)bytes) throw new IOException($"The drive gave only part of {what}.");
    }

    public void Dispose()
    {
        _h.Dispose();
        NativeMemory.AlignedFree(_buf);
    }
}

/// <summary>A disc in a drive. Every data sector is checked with its own error detection code and
/// read again when it does not match.</summary>
public sealed class DriveSource : DiscSource
{
    const int Tries = 8;
    readonly ICdDevice _dev;
    readonly Action<string> _log;
    readonly object _lock = new();              // one request at a time
    readonly List<(int number, bool audio, long lba)> _toc;
    readonly List<(long from, long to)> _empty = new();   // the gaps around the tracks: no files there
    public int Retried;

    public DriveSource(ICdDevice dev, string name, Action<string> log)
    {
        _dev = dev;
        _log = log;
        try {
            _toc = dev.Toc();
            if (_toc.Count < 2 || _toc[0].audio) throw new InvalidDataException("The disc in the drive is not a Saturn disc.");
        } catch { dev.Dispose(); throw; }
        Description = $"the disc in drive {name}: {_toc.Count(t => !t.audio)} data tracks, {_toc.Count(t => t.audio && t.number != 0xAA)} audio tracks";
    }

    public override void ReadRaw(long lba, int count, byte[] buf, int offset)
    {
        lock (_lock) {
            for (int done = 0; done < count; ) {
                long at = lba + done;
                int n = Math.Min(CdDrive.MaxSectors, count - done), o = offset + done * SaturnDisc.Raw;
                // the gaps hold nothing, and some drives take many seconds to give up on them
                var gap = _empty.FirstOrDefault(e => at >= e.from && at < e.to);
                if (gap.to > 0) {
                    n = (int)Math.Min(n, gap.to - at);
                    Array.Clear(buf, o, n * SaturnDisc.Raw);
                    done += n;
                    continue;
                }
                foreach (var e in _empty) if (e.from > at) n = (int)Math.Min(n, e.from - at);
                bool ok = true;
                try { _dev.Read(at, n, buf, o); } catch (IOException) { ok = false; }
                for (int i = 0; i < n; i++)
                    if (!ok || !IsGood(at + i, buf, o + i * SaturnDisc.Raw)) Again(at + i, buf, o + i * SaturnDisc.Raw);
                done += n;
            }
        }
    }

    static bool IsGood(long lba, byte[] buf, int o) => Edc.Good(buf, o) && Edc.Lba(buf, o) == lba;

    void Again(long lba, byte[] buf, int o)
    {
        string why = "its data does not match its check code.";
        for (int i = 0; i < Tries; i++) {
            try {
                _dev.Read(lba, 1, buf, o);
                if (IsGood(lba, buf, o)) { Retried++; return; }
            } catch (IOException e) { why = e.Message; }
        }
        throw new IOException($"The disc could not be read at sector {lba}: {why} Clean the disc and try again, or try another drive.");
    }

    public override List<DiscTrack> Layout(KnownDisc disc, Action<string> log)
    {
        var data = _toc.Where(t => !t.audio).ToList();
        var want = disc.Tracks.Where(t => !t.Audio).ToList();
        if (data.Count != want.Count || data.Zip(want).Any(x => x.First.lba != x.Second.Fad - 150))
            throw new InvalidDataException("This pressing of the disc has the right programs but another layout. Make a BIN/CUE of the disc and use that.");
        long end = disc.DataSectors;
        _empty.Add((want[0].Fad - 150 + want[0].Sectors, want[1].Fad - 150));
        _empty.Add((end - 150, end));
        for (int i = 0; i + 1 < _toc.Count; i++) {
            if (!_toc[i].audio) continue;
            var k = disc.Tracks.FirstOrDefault(t => t.Number == _toc[i].number);
            if (k == null || !k.Audio) continue;
            Audio.Add(new DriveAudio(this, k.Number, Math.Min(k.Sectors, _toc[i + 1].lba - _toc[i].lba), _toc[i].lba));
        }
        return disc.Tracks;
    }

    /// <summary>A track is read whole when its turn comes: reading several at once would only make the
    /// drive jump back and forth.</summary>
    sealed class DriveAudio : AudioTrack
    {
        readonly DriveSource _d;
        readonly long _lba;
        byte[] _pcm;
        public DriveAudio(DriveSource d, int number, long sectors, long lba) { _d = d; Number = number; Sectors = sectors; _lba = lba; }
        public override int Read(long first, int count, byte[] buf)
        {
            _pcm ??= _d.ReadAudio(_lba, (int)Sectors, Number);
            int n = (int)Math.Min(count, Sectors - first);
            if (n <= 0) return 0;
            Buffer.BlockCopy(_pcm, (int)first * SaturnDisc.Raw, buf, 0, n * SaturnDisc.Raw);
            return n;
        }
        public override void Dispose() => _pcm = null;
    }

    byte[] ReadAudio(long lba, int sectors, int track)
    {
        const int Raw = SaturnDisc.Raw;
        var pcm = new byte[sectors * Raw];
        lock (_lock) {
            int bad = 0;
            for (int done = 0; done < sectors; ) {
                int n = Math.Min(CdDrive.MaxSectors, sectors - done);
                try { _dev.Read(lba + done, n, pcm, done * Raw); }
                catch (IOException) {
                    for (int i = 0; i < n; i++) {
                        bool ok = false;
                        for (int k = 0; k < Tries && !ok; k++)
                            try { _dev.Read(lba + done + i, 1, pcm, (done + i) * Raw); ok = true; } catch (IOException) { }
                        if (!ok) { Array.Clear(pcm, (done + i) * Raw, Raw); bad++; }
                    }
                }
                done += n;
            }
            if (bad > 0) _log($"WARNING: track {track:00}: {bad} of {sectors} sectors could not be read, silent there ({bad / 75.0:0.00} s).");
        }
        return pcm;
    }

    public override void Dispose() { base.Dispose(); _dev.Dispose(); }
}
