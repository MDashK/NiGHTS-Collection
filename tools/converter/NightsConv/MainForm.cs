// MainForm.cs - the converter's window.
using System.Drawing;
using System.Reflection;

namespace NightsConv;

public sealed class MainForm : Form
{
    const AnchorStyles Left_ = AnchorStyles.Left, Right_ = AnchorStyles.Right, Top_ = AnchorStyles.Top, Bottom_ = AnchorStyles.Bottom;

    /// <summary>One of the two games: where its disc is and what was found there.</summary>
    sealed class Row
    {
        public TextBox Path = new() { Anchor = Left_ | Right_ | Top_ };
        public Button Browse = new() { Text = "Browse...", Anchor = Right_ | Top_ };
        public Button Cd = new() { Text = "CD drive", Anchor = Right_ | Top_ };
        public Label Found = new() { AutoSize = false, AutoEllipsis = true, Anchor = Left_ | Right_ | Top_ };
        public string Checked = "";
        public int Turn;
        public string Input => Path.Text.Trim('"', ' ');
    }

    readonly Row[] _rows = { new(), new() };
    readonly TextBox _output = new() { Anchor = Left_ | Right_ | Top_ };
    readonly Button _browseOut = new() { Text = "Browse...", Anchor = Right_ | Top_ };
    readonly Button _start = new() { Text = "Convert", Anchor = Right_ | Bottom_ };
    readonly ProgressBar _bar = new() { Anchor = Left_ | Right_ | Bottom_, Maximum = 1000 };
    readonly Label _step = new() { AutoSize = true, Anchor = Left_ | Bottom_ };
    readonly ToolTip _tip = new();
    readonly TextBox _log = new() {
        Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, WordWrap = true,
        Anchor = Left_ | Right_ | Top_ | Bottom_,
        Font = new Font(FontFamily.GenericMonospace, 8.5f), BackColor = SystemColors.Window };
    CancellationTokenSource _cts;

    public MainForm()
    {
        Text = "NiGHTS Collection - disc converter for the PS Vita";
        Font = new Font("Segoe UI", 9f);
        ClientSize = new Size(720, 540);
        MinimumSize = new Size(620, 480);
        StartPosition = FormStartPosition.CenterScreen;
        using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("app.ico"))
            if (s != null) Icon = new Icon(s);

        Controls.Add(new Label {
            Text = "Makes the game data for the PS Vita port from your own Sega Saturn discs (Europe or USA).\n" +
                   "For each game choose the disc image (.cue, or a .zip with it), or put the disc in the CD drive.\n" +
                   "One of the two games is enough.",
            Location = new Point(12, 8), Size = new Size(696, 52), Anchor = Left_ | Right_ | Top_ });
        string[] names = { "NiGHTS into Dreams:", "Christmas NiGHTS:" };
        for (int i = 0; i < 2; i++) {
            var r = _rows[i];
            int y = 66 + i * 52;
            Controls.Add(new Label { Text = names[i], Location = new Point(12, y + 4), AutoSize = true });
            r.Path.SetBounds(140, y, 376, 24);
            r.Browse.SetBounds(522, y - 1, 90, 26);
            r.Cd.SetBounds(618, y - 1, 90, 26);
            r.Found.SetBounds(140, y + 27, 568, 18);
            Controls.AddRange(new Control[] { r.Path, r.Browse, r.Cd, r.Found });
            r.Browse.Click += (_, _) => {
                using var d = new OpenFileDialog {
                    Title = "Choose the disc image",
                    Filter = "Disc image (*.cue;*.zip;*.bin;*.img;*.ccd;*.mdf;*.mds)|*.cue;*.zip;*.bin;*.img;*.ccd;*.mdf;*.mds|All files (*.*)|*.*" };
                if (d.ShowDialog(this) == DialogResult.OK) { r.Path.Text = d.FileName; Check(r); }
            };
            r.Cd.Click += (_, _) => UseDrive(r);
            r.Path.Leave += (_, _) => Check(r);
        }
        Controls.Add(new Label { Text = "Output folder:", Location = new Point(12, 174), AutoSize = true });
        _output.SetBounds(140, 170, 472, 24);
        _browseOut.SetBounds(618, 169, 90, 26);
        _output.Text = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Desktop), "NightsCollection");
        _log.SetBounds(12, 206, 696, 236);
        _step.Location = new Point(12, 452);
        _bar.SetBounds(12, 472, 696, 22);
        _start.SetBounds(588, 500, 120, 32);
        Controls.AddRange(new Control[] { _output, _browseOut, _log, _step, _bar, _start });

        _browseOut.Click += (_, _) => {
            using var d = new FolderBrowserDialog { Description = "Where to put the converted files", UseDescriptionForTitle = true };
            if (d.ShowDialog(this) == DialogResult.OK) _output.Text = d.SelectedPath;
        };
        _start.Click += async (_, _) => await StartAsync();
        AllowDrop = true;
        DragEnter += (_, e) => { if (_cts == null && e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy; };
        DragDrop += (_, e) => Dropped((string[])e.Data.GetData(DataFormats.FileDrop), PointToClient(new Point(e.X, e.Y)));
        FormClosing += (_, e) => {
            if (_cts != null && MessageBox.Show(this, "Stop the conversion?", Text, MessageBoxButtons.YesNo) == DialogResult.No) e.Cancel = true;
            else _cts?.Cancel();
        };
    }

    void Dropped(string[] files, Point at)
    {
        var images = files?.Where(f => Directory.Exists(f) || Path.GetExtension(f).ToLowerInvariant() is not ".bin" and not ".sub").ToList();
        if (images == null || images.Count == 0) images = files?.Take(1).ToList();
        if (images == null || images.Count == 0) return;
        if (images.Count > 1)
            for (int i = 0; i < 2; i++) { _rows[i].Path.Text = images[i]; Check(_rows[i]); }
        else {
            var r = at.Y >= _rows[1].Path.Top - 4 && at.Y < _output.Top ? _rows[1]       // dropped on a game's line
                  : at.Y < _rows[1].Path.Top || _rows[0].Input.Length == 0 ? _rows[0] : _rows[1];
            r.Path.Text = images[0];
            Check(r);
        }
    }

    void UseDrive(Row r)
    {
        var drives = DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.CDRom).Select(d => d.Name[..2]).ToList();
        if (drives.Count == 0) { MessageBox.Show(this, "Windows shows no CD drive on this computer.", Text); return; }
        if (drives.Count == 1) { r.Path.Text = drives[0]; Check(r, true); return; }
        var m = new ContextMenuStrip();
        foreach (var d in drives) m.Items.Add("Drive " + d, null, (_, _) => { r.Path.Text = d; Check(r, true); });
        m.Show(r.Cd, new Point(0, r.Cd.Height));
    }

    void Log(string s)
    {
        if (InvokeRequired) { BeginInvoke(() => Log(s)); return; }
        _log.AppendText(s + Environment.NewLine);
    }

    void Found(Row r, bool? ok, string text)
    {
        r.Found.Text = text;
        r.Found.ForeColor = ok == true ? Color.DarkGreen : ok == false ? Color.Firebrick : SystemColors.ControlText;
        _tip.SetToolTip(r.Found, text);
    }

    /// <summary>Says at once which disc it is (on a worker thread; the last one chosen counts).</summary>
    async void Check(Row r, bool again = false)
    {
        string path = r.Input;
        if (_cts != null || path == r.Checked && !again) return;
        r.Checked = path;
        int turn = ++r.Turn;
        if (path.Length == 0) { Found(r, null, ""); return; }
        Found(r, null, "Checking...");
        try {
            var disc = await Task.Run(() => { using var src = DiscSource.Open(path, _ => { }); return Converter.Identify(src, out _); });
            if (turn == r.Turn) Found(r, true, $"Found: {disc.Name}, {disc.Hz} Hz");
        } catch (Exception e) {
            if (turn == r.Turn) Found(r, false, e.Message);
        }
    }

    async Task StartAsync()
    {
        if (_cts != null) { _cts.Cancel(); _start.Enabled = false; return; }
        var inputs = _rows.Select(r => r.Input).Where(s => s.Length > 0).ToList();
        string output = _output.Text.Trim('"', ' ');
        if (inputs.Count == 0) { MessageBox.Show(this, "Choose the image of at least one of the two discs, or the CD drive with the disc in it.", Text); return; }
        if (output.Length == 0) { MessageBox.Show(this, "Choose an output folder.", Text); return; }

        _cts = new CancellationTokenSource();
        var controls = _rows.SelectMany(r => new Control[] { r.Path, r.Browse, r.Cd }).Append(_output).Append(_browseOut).ToList();
        _start.Text = "Stop";
        foreach (var c in controls) c.Enabled = false;
        _log.Clear();
        _bar.Value = 0;
        _step.Text = "Checking the discs...";
        var conv = new Converter { Log = Log, Progress = Show };
        var t0 = System.Diagnostics.Stopwatch.StartNew();
        try {
            var there = await Task.Run(() => inputs.Select(i => { using var s = DiscSource.Open(i, _ => { }); return Converter.Identify(s, out _); })
                                                   .Where(d => File.Exists(Path.Combine(Converter.GameDir(output, d), "toc.txt"))).ToList());
            if (there.Count > 0 && MessageBox.Show(this, "The output folder already has " + string.Join(" and ", there.Select(d => d.Name)) + ". Replace?",
                                                   Text, MessageBoxButtons.YesNo) != DialogResult.Yes) throw new OperationCanceledException();
            var made = await Task.Run(() => conv.Run(inputs, output, _cts.Token));
            Log($"Finished in {t0.Elapsed.TotalSeconds:0} s.");
            _step.Text = "Done";
            MessageBox.Show(this, "Done: " + string.Join(" and ", made.Select(d => d.Name)) + ".\n\n" +
                            "Copy the \"data\" folder in\n" + output + "\nto ux0: on the Vita (the games go in ux0:data/NightsCollection/).\n\n" +
                            "The same steps are in README.txt in that folder.", Text, MessageBoxButtons.OK, MessageBoxIcon.Information);
        } catch (OperationCanceledException) {
            Log("Stopped.");
            _step.Text = "Stopped";
        } catch (Exception e) {
            Log("ERROR: " + e.Message);
            _step.Text = "Not finished";
            MessageBox.Show(this, e.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
        } finally {
            _cts = null;
            _start.Text = "Convert";
            _start.Enabled = true;
            foreach (var c in controls) c.Enabled = true;
        }
    }

    int _shown = -1;
    void Show(int p, string s)          // from several threads, thousands of times: only the changes go to the window
    {
        if (Interlocked.Exchange(ref _shown, p) == p) return;
        BeginInvoke(() => { _bar.Value = Math.Clamp(p, 0, 1000); _step.Text = s; });
    }
}
