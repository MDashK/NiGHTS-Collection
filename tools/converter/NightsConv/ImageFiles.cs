// ImageFiles.cs - the files of a disc image: in a folder, or inside a ZIP.
using System.IO.Compression;

namespace NightsConv;

public abstract class ImageFiles : IDisposable
{
    protected readonly Dictionary<string, string> Real = new(StringComparer.OrdinalIgnoreCase);   // name -> path / entry
    public IEnumerable<string> Names => Real.Keys;
    public bool Has(string name) => Real.ContainsKey(Path.GetFileName(name.Replace('/', '\\')));
    protected string At(string name) => Real.TryGetValue(Path.GetFileName(name.Replace('/', '\\')), out var r) ? r
        : throw new FileNotFoundException("Missing file of the disc image: " + name);
    public abstract long Length(string name);
    public abstract Stream Open(string name);
    public string[] Lines(string name)
    {
        using var s = Open(name);
        var b = new byte[Math.Min(s.Length, 1 << 20)];
        s.ReadExactly(b);
        string t;
        try { t = new System.Text.UTF8Encoding(false, true).GetString(b).TrimStart('\uFEFF'); }
        catch (ArgumentException) { t = System.Text.Encoding.Latin1.GetString(b); }
        return t.Split('\n').Select(l => l.Trim()).ToArray();
    }
    /// <summary>Fills buf from position at of the file; false when the file is shorter.</summary>
    public virtual bool Peek(string name, long at, byte[] buf)
    {
        using var s = Open(name);
        s.Position = at;
        return s.ReadAtLeast(buf, buf.Length, false) == buf.Length;
    }
    public virtual void Dispose() { }
}

public sealed class FolderFiles : ImageFiles
{
    public FolderFiles(string dir) { foreach (var f in Directory.EnumerateFiles(dir)) Real[Path.GetFileName(f)] = f; }
    public override long Length(string name) => new FileInfo(At(name)).Length;
    public override Stream Open(string name) => new FileStream(At(name), FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16);
}

/// <summary>A ZIP's files, unpacked one at a time to a temporary file that goes away with its last reader.</summary>
public sealed class ZipFiles : ImageFiles
{
    readonly string _zip;
    readonly Dictionary<string, long> _length = new();
    readonly Dictionary<string, (string path, int users)> _open = new();
    readonly string _tempDir;

    public ZipFiles(string zip, string tempDir)
    {
        _zip = zip;
        _tempDir = tempDir;
        using var z = ZipFile.OpenRead(zip);
        foreach (var e in z.Entries) {
            if (e.Name.Length == 0) continue;
            Real.TryAdd(e.Name, e.FullName);
            _length[e.FullName] = e.Length;
        }
    }

    public override long Length(string name) => _length[At(name)];

    public override Stream Open(string name)
    {
        string entry = At(name);
        lock (_open) {
            if (!_open.TryGetValue(entry, out var o)) {
                string tmp = Path.Combine(_tempDir, "nightsconv_" + Guid.NewGuid().ToString("N")[..12] + ".tmp");
                try {
                    using var z = ZipFile.OpenRead(_zip);
                    z.GetEntry(entry).ExtractToFile(tmp);
                } catch {
                    File.Delete(tmp);
                    throw;
                }
                o = (tmp, 0);
            }
            _open[entry] = (o.path, o.users + 1);
            return new Unpacked(o.path, () => Release(entry));
        }
    }

    /// <summary>Straight from the ZIP: nothing is unpacked to the disk.</summary>
    public override bool Peek(string name, long at, byte[] buf)
    {
        using var z = ZipFile.OpenRead(_zip);
        using var s = z.GetEntry(At(name)).Open();
        var skip = new byte[1 << 16];
        while (at > 0) {
            int n = s.Read(skip, 0, (int)Math.Min(at, skip.Length));
            if (n == 0) return false;
            at -= n;
        }
        return s.ReadAtLeast(buf, buf.Length, false) == buf.Length;
    }

    void Release(string entry)
    {
        lock (_open) {
            var (path, users) = _open[entry];
            if (users > 1) { _open[entry] = (path, users - 1); return; }
            _open.Remove(entry);
            File.Delete(path);
        }
    }

    sealed class Unpacked : FileStream
    {
        Action _done;
        public Unpacked(string path, Action done) : base(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16) => _done = done;
        protected override void Dispose(bool disposing)
        {
            base.Dispose(disposing);
            var d = _done;
            _done = null;
            if (disposing) d?.Invoke();
        }
    }
}
