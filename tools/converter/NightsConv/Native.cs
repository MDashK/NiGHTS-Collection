// Native.cs - nightsnative.dll (../native): the OGG Vorbis encoder and the game's sound driver.
using System.Runtime.InteropServices;

namespace NightsConv;

static unsafe class Native
{
    const string Dll = "nightsnative.dll";
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
    static extern IntPtr nc_ogg_open([MarshalAs(UnmanagedType.LPWStr)] string path, int rate, float quality, int serial);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
    static extern int nc_ogg_write(IntPtr o, byte* pcm, int frames);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
    static extern int nc_ogg_close(IntPtr o, int finish);
    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
    static extern int nc_sound(byte* driver, int driverLen, byte* bank, int bankLen, int seqBank, int number, short* pcm, int frames);

    /// <summary>16-bit stereo 44.1 kHz to an OGG Vorbis file with exactly the frames written.</summary>
    public sealed class OggWriter : IDisposable
    {
        IntPtr _h;
        readonly string _path;
        public OggWriter(string path, float quality, int serial)
        {
            _path = path;
            _h = nc_ogg_open(path, 44100, quality, serial);
            if (_h == IntPtr.Zero) throw new IOException("Cannot write " + path);
        }
        public void Write(byte[] pcm, int bytes)
        {
            fixed (byte* p = pcm)
                if (nc_ogg_write(_h, p, bytes / 4) == 0) throw new IOException("Writing " + _path + " failed (disk full?)");
        }
        public void Finish()
        {
            var h = _h;
            _h = IntPtr.Zero;
            if (nc_ogg_close(h, 1) == 0) throw new IOException("Writing " + _path + " failed (disk full?)");
        }
        public void Dispose()
        {
            if (_h != IntPtr.Zero) nc_ogg_close(_h, 0);
            _h = IntPtr.Zero;
        }
    }

    /// <summary>One sound of the game's sound driver, or null when the driver does not answer.</summary>
    public static short[] Sound(byte[] driver, byte[] bank, int seqBank, int number, int frames)
    {
        var pcm = new short[frames * 2];
        fixed (byte* d = driver, b = bank)
        fixed (short* o = pcm)
            return nc_sound(d, driver.Length, b, bank.Length, seqBank, number, o, frames) != 0 ? pcm : null;
    }
}
