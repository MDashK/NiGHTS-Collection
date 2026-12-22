// Discs.cs - the discs the port was made from. The VPK holds the games' programs recompiled from
// exactly these discs, so the converter takes only discs with the same program files.
namespace NightsConv;

public sealed class DiscTrack
{
    public int Number;
    public bool Audio;
    public int Fad;                // where the track starts (INDEX 01), in frames; LBA = FAD - 150
    public int Sectors;            // without the next track's pregap
}

public sealed class KnownDisc
{
    /// <summary>The game's folder in ux0:data/NightsCollection.</summary>
    public string Id;
    public string Title, Region, Product, Version;
    public int Hz;
    /// <summary>md5 of 0NIGHTS (the main program); of it and the Modules' .PRS files together;
    /// of the data tracks as raw sectors (the Redump dump).</summary>
    public string MainMd5, CodeMd5, DataMd5;
    public string Modules;
    public string Toc { init => Tracks = Parse(value); }
    public int LeadOut;
    public List<DiscTrack> Tracks { get; private init; }

    public bool Christmas => Id.StartsWith("xmas");
    public string Name => $"{Title} ({Region})";
    /// <summary>Sectors of the data tracks, from LBA 0 to the end of track 2.</summary>
    public int DataSectors { get { var t = Tracks.Last(t => !t.Audio); return t.Fad - 150 + t.Sectors; } }

    static List<DiscTrack> Parse(string s) => s.Split(' ').Select((w, i) => {
        var n = w[1..].Split('+');
        return new DiscTrack { Number = i + 1, Audio = w[0] == 'A', Fad = int.Parse(n[0]), Sectors = int.Parse(n[1]) };
    }).ToList();

    public static readonly KnownDisc[] All = {
        new() {
            Id = "nights", Title = "NiGHTS into Dreams...", Region = "Europe", Hz = 50, Product = "MK-81020", Version = "V1.001",
            MainMd5 = "5b35c424ce0a4a8d2734daf4a5de049a",
            Modules = "END PRG1M PRG1P PRG2M PRG2P PRG3M PRG3P PRG4M PRG4P PRG5M PRG5P PRG6M PRG6P PRG7M PRG7P PRGMOVIE SEL",
            CodeMd5 = "ee122390e923a27e2114b25a699f7a74",
            DataMd5 = "763a4980db7772c716eb13bcb03d0753",
            Toc = "D150+19737 D20037+78182 A98369+755 A99274+752 A100176+698 A101024+853 A102027+1060 A103237+9450 A112837+9450 A122437+9450 A132037+9450 A141637+9450 A151237+9450 A160837+9000 A169987+2405 A172542+9106 A181798+6480 A188428+6525 A195103+6526 A201779+6526 A208455+25429", LeadOut = 233884,
        },
        new() {
            Id = "nightsu", Title = "NiGHTS into Dreams...", Region = "USA", Hz = 60, Product = "MK-81020", Version = "V1.000",
            MainMd5 = "620868ce36294feaf48273d80576d682",
            Modules = "END PRG1M PRG1P PRG2M PRG2P PRG3M PRG3P PRG4M PRG4P PRG5M PRG5P PRG6M PRG6P PRG7M PRG7P PRGMOVIE SEL",
            CodeMd5 = "6872c64da36950ccca4c47f5e5bd8155",
            DataMd5 = "5cb1d9b90fae2f774d8f296887eb7fcd",
            Toc = "D150+19560 D19935+78182 A98267+755 A99172+752 A100074+698 A100922+926 A101925+1058 A103135+9448 A112735+9448 A122335+9448 A131935+9448 A141535+9448 A151135+9448 A160735+8998 A169885+2403 A172440+9106 A181696+6480 A188326+6525 A195001+6526 A201677+6524 A208353+25430", LeadOut = 233783,
        },
        new() {
            Id = "xmas", Title = "Christmas NiGHTS into Dreams...", Region = "Europe", Hz = 50, Product = "610-6483", Version = "V1.000",
            MainMd5 = "802d5d04c3212b9c348c44a91d84039e",
            Modules = "ALVIEW END MEKURI PRG1M PRG1MX PRG1P PRG1PM PRG1PX PRG1PXM PRG2M PRG2P PRGGOODS PRGMBOX PRGMOVIE PRGMOVX PRGMUSE PRGOMOV SEL",
            CodeMd5 = "72382facc64d6165ed76f67f17b00199",
            DataMd5 = "81ebcdaee8c0c751a3b56208120b2d6c",
            Toc = "D150+13563 D13863+112149 A126162+755 A127067+752 A127969+853 A128972+1060 A130182+9649 A139981+9246 A149377+9450 A158977+9225 A168352+8287 A176789+6526 A183465+4502 A188117+4141 A192408+4159 A196717+3606 A200473+6480 A207103+23592 A230845+23504 A254499+19874", LeadOut = 274373,
        },
        new() {
            Id = "xmasu", Title = "Christmas NiGHTS into Dreams...", Region = "USA", Hz = 60, Product = "MK-81067", Version = "V1.001",
            MainMd5 = "31ef33bebd8acee301dacb1e5f6c77eb",
            Modules = "ALVIEW END MEKURI PRG1M PRG1MX PRG1P PRG1PM PRG1PX PRG1PXM PRG2M PRG2P PRGGOODS PRGMBOX PRGMOVIE PRGMOVX PRGMUSE PRGOMOV SEL",
            CodeMd5 = "35567cbbf9a13e99cfb09e2c0afc4a06",
            DataMd5 = "13166f29502a71ecf7b7feb73c725c91",
            Toc = "D150+13224 D13674+112149 A125973+755 A126878+752 A127780+853 A128783+1060 A129993+9649 A139792+9246 A149188+9450 A158788+9225 A168163+8287 A176600+6526 A183276+4502 A187928+4141 A192219+4159 A196528+3606 A200284+6480 A206914+23592 A230656+23504 A254310+19874", LeadOut = 274184,
        },
    };
}
