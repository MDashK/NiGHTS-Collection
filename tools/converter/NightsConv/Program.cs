namespace NightsConv;

static class Program
{
    [STAThread]
    static int Main(string[] args)
    {
        System.Globalization.CultureInfo.DefaultThreadCurrentCulture = System.Globalization.CultureInfo.CurrentCulture =
            System.Globalization.CultureInfo.InvariantCulture;      // the texts are in English
        // without a window (scripts, tests):
        //   NightsConv.exe --cli <output> <disc> [<disc>]     a disc: a .cue, a .zip or a CD drive (D:)
        //   NightsConv.exe --check <disc>...                  only says which disc it is
        if (args.Length >= 2 && args[0] == "--check") {
            int bad = 0;
            foreach (var a in args.Skip(1)) {
                try {
                    using var src = DiscSource.Open(a, Console.WriteLine);
                    Console.WriteLine(Converter.Identify(src, out _).Name + " - " + src.Description);
                } catch (Exception e) {
                    Console.WriteLine("ERROR: " + e.Message);
                    bad = 1;
                }
            }
            return bad;
        }
        if (args.Length >= 3 && args[0] == "--cli") {
            var t = System.Diagnostics.Stopwatch.StartNew();
            try {
                new Converter { Log = Console.WriteLine }.Run(args.Skip(2).ToList(), args[1], CancellationToken.None);
                Console.WriteLine($"Finished in {t.Elapsed.TotalSeconds:0} s.");
                return 0;
            } catch (Exception e) {
                Console.WriteLine("ERROR: " + e.Message);
                return 1;
            }
        }
        ApplicationConfiguration.Initialize();
        Application.Run(new MainForm());
        return 0;
    }
}
