// zaimport [--no-keys] [--title-keys <file>] <prod.keys> <out dir> <package>...: the game files ZA Recomp runs from,
// made from the player's own Switch packages (.xci / .nsp: base game, update, DLC; .nup: an unencrypted NX package whose
// update tree is the same game data) and keys, as the console mounts them: <out>/exefs/ (the update's when there is one),
// <out>/romfs.bin (an .xci/.nsp base RomFS with the update applied: BKTR) or <out>/romfs/ (a .nup base+update tree),
// and <out>/aoc/<title id>.bin (each DLC's RomFS image). A .nup needs no keys; .nsp/.xci packages do.
// Title keys come from the packages' tickets, else --title-keys or title.keys next to prod.keys (also title.keys.txt:
// a name Windows' hidden extensions make easy to end up with).
// Progress on stdout: "progress <bytes done> <bytes total>"; a failure: exit 1 and "error: <reason>" as the last line.
// Published self-contained (runtime/ui/launcher.mm runs it from zaimport/ next to the exe).
using LibHac;
using LibHac.Common;
using LibHac.Common.Keys;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.FsSystem;
using LibHac.Spl;
using LibHac.Tools.Es;
using LibHac.Tools.Fs;
using LibHac.Tools.FsSystem;
using LibHac.Tools.FsSystem.NcaUtils;
using System.Security.Cryptography;
using System.Text;
using Path = System.IO.Path;

const ulong ZaBase = 0x0100F43008C44000;  // Pokémon Legends Z-A (update: +0x800, DLC: +0x1000 + n)
const ulong MarkerDlcTitleId = 0x0100F43008C45002;  // the Mega Dimension DLC (its package: see "keyless" below)
const long MarkerDlcNcaSize = 114688;
// In <out dir> while its game files are being replaced: a set-up cut short (a crash, a full disk) isn't a whole game, and the
// start screen would call it one now that the compiled code stays (runtime/ui/launcher.mm check_copied_files)
const string Incomplete = ".incomplete";
const string MarkerDlcNcaSha256 = "CB554C01FB6B07E7FD06B7026E3728F2DBBB903B780F9AD22BCF6CD51A097FBC";

// (the error line is read by the start screen as UTF-8: without this "Pokémon ...nsp" came out as "Pok?mon ...nsp", #96)
// (a writer of its own: Console.OutputEncoding needs a console, and the start screen starts this without a usable one)
Console.SetOut(new StreamWriter(Console.OpenStandardOutput(), new System.Text.UTF8Encoding(false)) { AutoFlush = true });

try
{
    return Run(args);
}
catch (MissingKeyException e)  // (which key, and what to do about it: the players' most common problem)
{
    if (e.Type == LibHac.Common.Keys.KeyType.Title)
        return Fail("a title key is missing: put title.keys from your Switch in the folder with the game files " +
                    "(packages without their ticket need it)");
    return Fail($"your prod.keys has no {e.Name}: it comes from a Switch firmware older than the game or its " +
                "update needs. Dump the keys again (Lockpick_RCM) on a Switch updated to the latest firmware");
}
catch (NupException e)
{
    return Fail(e.Message);
}
catch (Exception e)
{
    Console.WriteLine($"error: {e.Message}");
    return 1;
}

static int Fail(string why)
{
    Console.WriteLine($"error: {why}");
    return 1;
}

// What a file that opened but has no NSP / XCI / NUP layout really is: the size and first bytes say a failed download
// or copy (empty, or zeros) from another format at once, and it's what a report needs (#96)
static string NotAPackage(string pkg)
{
    var name = Path.GetFileName(pkg);
    using var f = File.OpenRead(pkg);
    var head = new byte[4];
    int got = f.Read(head, 0, 4);
    string size = $"{f.Length / (1024.0 * 1024.0):0.0} MB", magic = Convert.ToHexString(head, 0, got);
    if (got < 4 || head.All(b => b == 0))
        return $"{name}: this file is empty or wasn't downloaded / copied completely ({size}). Get it again";
    return $"{name}: not an NSP, XCI or NUP ({size}, starts with {magic}). Dump this package again from your Switch";
}

// A .nup starts with "NUP" + its major version. The reader itself reports an unsupported version.
static bool IsNup(string path)
{
    using var f = File.OpenRead(path);
    var head = new byte[3];
    return f.Read(head, 0, 3) == 3 && head.AsSpan().SequenceEqual("NUP"u8);
}

static int Run(string[] args)
{
    string? titleKeys = null;  // (--title-keys: the launcher found it by its contents, whatever its name)
    bool noKeys = false;       // (--no-keys: a .nup-only import; the start screen passes this)
    bool installed = false;    // (--installed: <out dir> holds a whole game, so packages with only add-ons go into it)
    while (args.Length > 0)
    {
        if (args[0] == "--title-keys" && args.Length >= 2) (titleKeys, args) = (args[1], args[2..]);
        else if (args[0] == "--no-keys") (noKeys, args) = (true, args[1..]);
        else if (args[0] == "--installed") (installed, args) = (true, args[1..]);
        else break;
    }
    string keysPath = "", outDir;
    string[] packages;
    if (noKeys)
    {
        if (args.Length < 2) return Fail("usage: zaimport [--no-keys] [--title-keys <title.keys>] <prod.keys> <out dir> " +
                                         "<package.xci|nsp|nup>...");
        outDir = args[0];
        packages = args[1..];
    }
    else
    {
        if (args.Length < 3) return Fail("usage: zaimport [--title-keys <title.keys>] <prod.keys> <out dir> " +
                                         "<package.xci|nsp|nup>...");
        keysPath = args[0];
        outDir = args[1];
        packages = args[2..];
    }
    if (noKeys && titleKeys != null)
        return Fail("--title-keys is only used with a prod.keys; a .nup has no keys");

    KeySet? ks = null;
    if (!noKeys)
    {
        string keyDir = Path.GetDirectoryName(Path.GetFullPath(keysPath))!;
        titleKeys ??= new[] { "title.keys", "title.keys.txt" }
            .Select(n => Path.Combine(keyDir, n)).FirstOrDefault(File.Exists);
        ks = ExternalKeyReader.ReadKeyFile(keysPath, titleKeys);
        if (ks.HeaderKey.IsZeros())
            return Fail($"{Path.GetFileName(keysPath)} has no header_key: it isn't a complete prod.keys. Dump the keys from " +
                        "your Switch with Lockpick_RCM and use its prod.keys");
    }

    // every NCA of every .xci/.nsp and every package of every .nup (the files stay open for the NCA storages)
    var ncas = new List<(Nca nca, string name)>();
    var markerHashes = new Dictionary<string, string>();  // (NCAs of the Mega Dimension DLC's size: their SHA-256)
    var nups = new List<NupReader>();
    foreach (var pkg in packages)
    {
        if (IsNup(pkg))
        {
            nups.Add(new NupReader(pkg));
            continue;
        }
        if (noKeys)
            return Fail($"prod.keys is needed for {Path.GetFileName(pkg)} (.nsp / .xci); a .nup does not need one");
        var st = new LocalStorage(pkg, FileAccess.Read);
        IFileSystem fs;
        if (IsXci(st))
        {
            var xci = new Xci(ks!, st);
            if (!xci.HasPartition(XciPartitionType.Secure)) return Fail($"{Path.GetFileName(pkg)}: no secure partition");
            fs = xci.OpenPartition(XciPartitionType.Secure);
        }
        else
        {
            var pfs = new PartitionFileSystem();
            if (pfs.Initialize(st).IsFailure()) return Fail(NotAPackage(pkg));
            fs = pfs;
        }
        foreach (var e in fs.EnumerateEntries("/", "*.tik"))
        {
            using var f = new UniqueRef<IFile>();
            fs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
            var t = new Ticket(f.Get.AsStream());
            var key = t.GetTitleKey(ks!);
            if (key != null) ks!.ExternalKeySet.Add(new RightsId(t.RightsId), new AccessKey(key));
        }
        foreach (var e in fs.EnumerateEntries("/", "*.nca"))
        {
            var f = new UniqueRef<IFile>();
            fs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
            if (e.Size == MarkerDlcNcaSize)  // (small: hashed whole, see "keyless" below)
            {
                var bytes = new byte[e.Size];
                f.Get.Read(out _, 0, bytes).ThrowIfFailure();
                markerHashes[$"{Path.GetFileName(pkg)}/{e.Name}"] = Convert.ToHexString(SHA256.HashData(bytes));
            }
            ncas.Add((new Nca(ks!, f.Release().AsStorage()), $"{Path.GetFileName(pkg)}/{e.Name}"));
        }
    }

    // .nup packages: the base and the highest update, plus every add-on. An update's code and data are the full ones
    // (NUP v1 update trees are not deltas); the add-ons are the Switch 2 Edition upgrade and the DLC entitlements.
    (NupReader Reader, NupPackage Package)? nupBase = null, nupUpdate = null;
    var nupAddons = new List<(NupReader Reader, NupPackage Package)>();
    foreach (var r in nups)
    {
        foreach (var p in r.Packages)
        {
            Console.WriteLine($"{Path.GetFileName(r.Path)}: {p.KindName} {p.TitleId:x16} v{p.Version:#x}");
            if ((p.TitleId & ~0x1FFFUL) != ZaBase) continue;
            switch (p.Kind)
            {
                case 0:
                    if (nupBase == null || p.Version > nupBase.Value.Package.Version) nupBase = (r, p);
                    break;
                case 1:
                    if (nupUpdate == null || p.Version > nupUpdate.Value.Package.Version) nupUpdate = (r, p);
                    break;
                case 2:
                    nupAddons.Add((r, p));
                    break;
            }
        }
    }

    Nca? base_ = null, upd = null;
    string baseName = "the base game", updName = "the update";  // (the package each came from: an integrity failure names it)
    var dlcs = new List<Nca>();
    var dlcNames = new Dictionary<Nca, string>();
    foreach (var (nca, name) in ncas)
    {
        ulong tid = nca.Header.TitleId;
        if ((tid & ~0x1FFFUL) != ZaBase) continue;
        Console.WriteLine($"{name}: title {tid:x16} {nca.Header.ContentType}");
        if (nca.Header.ContentType == NcaContentType.Program)
        {
            // (the update's program NCA carries the base title id too: its data section is a patch)
            if (IsPatch(nca)) { upd = nca; updName = name; }
            else if (tid == ZaBase) { base_ = nca; baseName = name; }
        }
        else if (nca.Header.ContentType == NcaContentType.PublicData)
        {
            dlcs.Add(nca);
            dlcNames[nca] = name;
        }
    }
    // A DLC package without its ticket (an .nsp with no .tik) can't be decrypted without the title key from elsewhere.
    // The Mega Dimension DLC's data is only a marker: a RomFS holding one empty keyfile.dat (the game mounts it and loads
    // that file). That exact package, known by its NCA's SHA-256 (the NCA's name is the hash's first half), is turned
    // into the same RomFS without the key (#341: the 114 KB download of the DLC has no ticket).
    // Several packages of one add-on (#341: players tried more than one DLC download and left them all in the folder):
    // every one was written to the same aoc/<title id>.bin, the last one winning. One is chosen: the known package
    // first, then one whose title key is here, else the last; the others are named and left out.
    bool HasKey(Nca d) => !d.Header.HasRightsId || ks!.ExternalKeySet.Contains(new RightsId(d.Header.RightsId));
    bool Known(Nca d) => markerHashes.TryGetValue(dlcNames[d], out var kh) && kh == MarkerDlcNcaSha256;
    foreach (var g in dlcs.GroupBy(d => d.Header.TitleId).Where(g => g.Count() > 1).ToList())
    {
        var pick = g.Select((d, i) => (d, score: (Known(d) ? 2 : 0) + (HasKey(d) ? 1 : 0), i))
                    .OrderBy(x => x.score).ThenBy(x => x.i).Last().d;
        Console.WriteLine($"add-on {g.Key:x16}: {g.Count()} packages ({string.Join(", ", g.Select(d => dlcNames[d]))}): " +
                          $"using {dlcNames[pick]}");
        foreach (var d in g) if (d != pick) dlcs.Remove(d);
    }
    foreach (var d in dlcs)
        Console.WriteLine($"add-on {d.Header.TitleId:x16}: {dlcNames[d]}" +
                          (markerHashes.TryGetValue(dlcNames[d], out var dh) ? $" (NCA SHA-256 {dh}{(Known(d) ? ", the known package" : "")})" : ""));
    var addonSources = dlcs.ToDictionary(d => d.Header.TitleId,
                                         d => dlcNames[d] + (Known(d) ? " (the known Mega Dimension package)" : ""));

    var keyless = new List<(ulong TitleId, NupRomFs.Layout Layout)>();
    foreach (var d in dlcs.ToList())
    {
        if (!d.Header.HasRightsId || ks!.ExternalKeySet.Contains(new RightsId(d.Header.RightsId))) continue;
        if (d.Header.TitleId != MarkerDlcTitleId || !markerHashes.TryGetValue(dlcNames[d], out var h) || h != MarkerDlcNcaSha256)
            continue;
        dlcs.Remove(d);
        if (keyless.Any(k => k.TitleId == d.Header.TitleId)) continue;
        var empty = new NupRomFs.Entry("keyfile.dat", 0, SHA256.HashData(Array.Empty<byte>()), () => Stream.Null);
        keyless.Add((d.Header.TitleId, NupRomFs.Build(new List<NupRomFs.Entry> { empty })));
        Console.WriteLine($"{dlcNames[d]}: no ticket, but it's the known Mega Dimension DLC package (SHA-256 match): " +
                          "its RomFS made without the title key");
        addonSources[d.Header.TitleId] = dlcNames[d] + " (the known Mega Dimension package, no ticket: RomFS made without the key)";
    }
    bool useNup = nupBase != null || nupUpdate != null;
    // Only the DLC in the folder: added to the game that is set up already, whose files (and compiled code) stay (#570)
    bool addOnly = installed && !useNup && base_ == null && upd == null && dlcs.Count + keyless.Count + nupAddons.Count > 0;
    if (!useNup && base_ == null && !addOnly)
        return Fail(ncas.Count == 0 && nups.Count == 0 ? "no game packages found" : "the base game of Pokémon Legends Z-A isn't among these files");
    if (useNup && (base_ != null || upd != null))
        Console.WriteLine("note: using the .nup's base/update; the .nsp/.xci base/update in this folder is ignored");
    foreach (var n in new[] { base_, upd }.Concat(dlcs))
        if (n != null && n.Header.HasRightsId && !ks!.ExternalKeySet.Contains(new RightsId(n.Header.RightsId)))
            return Fail($"no title key for {n.Header.TitleId:x16}: put title.keys from your Switch in the folder with " +
                        "the game files (packages without their ticket need it)");

    Directory.CreateDirectory(outDir);

    // The add-ons: an .nsp's DLC is an NCA data section; a .nup's is a plain tree that has to be put back into a RomFS
    // image. The Switch 2 Edition's upgrade pack (0100f43008c45001) is a 0-byte dummy in the .nup, but the game's aoc
    // service still has to see it: its presence is the entitlement. If an .nsp DLC has the same title id it wins.
    var dlcIds = new HashSet<ulong>(dlcs.Select(d => d.Header.TitleId).Concat(keyless.Select(k => k.TitleId)));
    var nupAddonImages = new List<(ulong TitleId, NupRomFs.Layout Layout)>(keyless);
    foreach (var (reader, pkg) in nupAddons)
    {
        if (dlcIds.Contains(pkg.TitleId))
        {
            Console.WriteLine($"add-on {pkg.TitleId:x16} from the .nup is superseded by the .nsp DLC");
            continue;
        }
        if (!pkg.HasRomfs)
        {
            Console.WriteLine($"add-on {pkg.TitleId:x16} has no RomFS; skipped");
            continue;
        }
        var entries = new List<NupRomFs.Entry>();
        foreach (var (path, file) in reader.EnumerateFiles(pkg.RomfsDir))
            entries.Add(new NupRomFs.Entry(path, file.Size, file.Sha256, () => reader.OpenFile(file)));
        nupAddonImages.Add((pkg.TitleId, NupRomFs.Build(entries)));
        addonSources.TryAdd(pkg.TitleId, $"{Path.GetFileName(reader.Path)} (.nup add-on)");
        Console.WriteLine($"add-on {pkg.TitleId:x16}: {entries.Count} RomFS file(s), image {nupAddonImages[^1].Layout.ImageSize} bytes");
    }

    ImportProgress progress;
    if (addOnly)
    {
        var dlcImages = OpenDlcImages(dlcs, outDir, out long total);
        foreach (var (_, layout) in nupAddonImages) total += checked((long)layout.ImageSize);
        progress = new ImportProgress(total);
        WriteAddonImages(nupAddonImages, dlcImages, outDir, progress);
    }
    else if (useNup)
    {
        PrepareNupOutput(outDir);
        var exefs = new Dictionary<string, (NupReader Reader, NupFile File)>(StringComparer.Ordinal);
        var romfs = new Dictionary<string, (NupReader Reader, NupFile File)>(StringComparer.Ordinal);
        if (nupBase != null)
        {
            AddNupTree(exefs, nupBase.Value.Reader, nupBase.Value.Package.ExefsDir);
            AddNupTree(romfs, nupBase.Value.Reader, nupBase.Value.Package.RomfsDir);
        }
        if (nupUpdate != null)
        {
            AddNupTree(exefs, nupUpdate.Value.Reader, nupUpdate.Value.Package.ExefsDir);
            AddNupTree(romfs, nupUpdate.Value.Reader, nupUpdate.Value.Package.RomfsDir);
        }
        if (exefs.Count == 0) return Fail("the .nup's game packages have no exefs (main)");
        if (romfs.Count == 0) return Fail("the .nup's game packages have no romfs");

        var dlcImages = OpenDlcImages(dlcs, outDir, out long dlcBytes);
        long total = 0;
        foreach (var (_, file) in exefs.Values) total += checked((long)file.Size);
        foreach (var (_, file) in romfs.Values) total += checked((long)file.Size);
        foreach (var (_, layout) in nupAddonImages) total += checked((long)layout.ImageSize);
        total += dlcBytes;
        progress = new ImportProgress(total);
        ExtractNupTree(exefs, Path.Combine(outDir, "exefs"), progress);
        ExtractNupTree(romfs, Path.Combine(outDir, "romfs"), progress);
        WriteAddonImages(nupAddonImages, dlcImages, outDir, progress);
        Console.WriteLine($"exefs from the .nup {(nupUpdate != null ? "update" : "base")}");
        LogMainBuildId(Path.Combine(outDir, "exefs", "main"));
    }
    else
    {
        PrepareNcaOutput(outDir);
        var code = upd ?? base_;
        long exefsBytes = 0;
        using (var exefs = code!.OpenFileSystem(NcaSectionType.Code, IntegrityCheckLevel.ErrorOnInvalid))
        {
            foreach (var e in exefs.EnumerateEntries("/", "*")) exefsBytes += checked((long)e.Size);
        }
        var images = new List<(IStorage st, string path)>
        {
            (upd != null ? base_!.OpenStorageWithPatch(upd, NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid)
                         : base_!.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid),
             Path.Combine(outDir, "romfs.bin"))
        };
        foreach (var d in dlcs)
            images.Add((d.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid),
                        Path.Combine(outDir, "aoc", $"{d.Header.TitleId:x16}.bin")));
        long total = exefsBytes;
        var imageSizes = new long[images.Count];
        for (int i = 0; i < images.Count; i++)
        {
            images[i].st.GetSize(out long size).ThrowIfFailure();
            imageSizes[i] = size;
            total += size;
        }
        foreach (var (_, layout) in nupAddonImages) total += checked((long)layout.ImageSize);
        progress = new ImportProgress(total);

        using (var exefs = code.OpenFileSystem(NcaSectionType.Code, IntegrityCheckLevel.ErrorOnInvalid))
        {
            foreach (var e in exefs.EnumerateEntries("/", "*"))
            {
                using var f = new UniqueRef<IFile>();
                exefs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                f.Get.GetSize(out long sz).ThrowIfFailure();
                var data = new byte[sz];
                f.Get.Read(out _, 0, data).ThrowIfFailure();
                File.WriteAllBytes(Path.Combine(outDir, "exefs", e.Name), data);
                progress.Add(sz);
            }
        }
        Console.WriteLine($"exefs from {(upd != null ? "the update" : "the base game")}");
        if (dlcs.Count > 0) Directory.CreateDirectory(Path.Combine(outDir, "aoc"));
        var buf = new byte[8 << 20];
        for (int i = 0; i < images.Count; i++)
        {
            var (st, path) = images[i];
            using var f = File.Create(path + ".part");
            for (long off = 0; off < imageSizes[i]; off += buf.Length)
            {
                int n = (int)Math.Min(buf.Length, imageSizes[i] - off);
                Result r;
                try { r = st.Read(off, buf.AsSpan(0, n)); }
                catch (HorizonResultException e) { r = e.ResultValue; }  // (LibHac's integrity layer throws its failures)
                if (r.IsFailure() && IsDataDamaged(r))
                {
                    f.Close();
                    File.Delete(path + ".part");
                    // (the RomFS with the update applied reads both packages: the base alone tells which one it is)
                    string who = i > 0 ? dlcNames[dlcs[i - 1]]
                               : upd == null || !DataVerifies(base_!.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid)) ? baseName
                               : updName;
                    return Fail($"{who} is damaged: part of its game data doesn't match the package's own checksums " +
                                $"(at {off:x} of the {(i > 0 ? "DLC" : "game")} data). The game would crash or freeze where it " +
                                "reads it. Copy or dump that package from your Switch again, then choose the folder again");
                }
                r.ThrowIfFailure();
                f.Write(buf, 0, n);
                progress.Add(n);
            }
            f.Close();
            File.Move(path + ".part", path, true);
        }
        WriteAddonImages(nupAddonImages, Array.Empty<(IStorage St, string Path)>(), outDir, progress);
        LogMainBuildId(Path.Combine(outDir, "exefs", "main"));
    }

    // aoc/<title id>.src: the package each add-on came from (the game's log names it: runtime/services/misc.c, #341)
    foreach (var (tid, src) in addonSources)
        if (File.Exists(Path.Combine(outDir, "aoc", $"{tid:x16}.bin")))
            File.WriteAllText(Path.Combine(outDir, "aoc", $"{tid:x16}.src"), src + "\n");
    if (!addOnly) File.Delete(Path.Combine(outDir, Incomplete));
    int addons = nupAddonImages.Count + dlcs.Count;
    Console.WriteLine(addOnly ? $"done: {addons} add-on(s) added to the game that is set up"
                              : $"done: update {(upd != null || nupUpdate != null ? "applied" : "none")}, {addons} add-on(s)");
    return 0;
}

// A read that failed its integrity check: the data doesn't match the NCA's hash tree (LibHac's "data corrupted" range,
// fs 2002-4000..4999, e.g. ResultFsNonRealDataVerificationFailed 2002-4604). #173: players crashed leaving the lab with
// "OODLE ERROR : LZ corruption" on one 71548-byte block of data.trpfs whose bytes, on their disk, differ from the game's
// (the 1.5 MB read around it hashed differently from a clean 2.0.2 import; their other 22 reads matched) - the import
// copied damaged package data without checking it (IntegrityCheckLevel.None until then). Every block is checked now:
// the clean 2.0.2 base + update import took 14 s with the checks, and one flipped byte in the update stopped it.
static bool IsDataDamaged(Result r) => r.Module == 2 && r.Description >= 4000 && r.Description < 5000;

// Whether a whole storage reads back without an integrity failure (only after one: it reads all of it)
static bool DataVerifies(IStorage st)
{
    st.GetSize(out long size).ThrowIfFailure();
    var buf = new byte[8 << 20];
    for (long off = 0; off < size; off += buf.Length)
    {
        Result r;
        try { r = st.Read(off, buf.AsSpan(0, (int)Math.Min(buf.Length, size - off))); }
        catch (HorizonResultException e) { r = e.ResultValue; }
        if (r.IsFailure()) return !IsDataDamaged(r);
    }
    return true;
}

static bool IsPatch(Nca nca)
{
    int i = Nca.GetSectionIndexFromType(NcaSectionType.Data, nca.Header.ContentType);
    return nca.Header.IsSectionEnabled(i) && nca.Header.GetFsHeader(i).IsPatchSection();
}

static bool IsXci(IStorage st)
{
    var magic = new byte[4];
    return st.Read(0x100, magic).IsSuccess() && magic.AsSpan().SequenceEqual("HEAD"u8);
}

// The .nup's trees: base first, then update, so the update's files replace the base's (and a base-only file, like
// arc/data.trfmd.bkup, stays).
static void AddNupTree(Dictionary<string, (NupReader Reader, NupFile File)> map, NupReader reader, uint dir)
{
    if (dir == uint.MaxValue) return;
    foreach (var (path, file) in reader.EnumerateFiles(dir)) map[path] = (reader, file);
}

static void PrepareNupOutput(string outDir)
{
    Directory.CreateDirectory(outDir);
    File.WriteAllText(Path.Combine(outDir, Incomplete), "");
    string exefs = Path.Combine(outDir, "exefs"), romfs = Path.Combine(outDir, "romfs");
    if (Directory.Exists(exefs)) Directory.Delete(exefs, true);
    Directory.CreateDirectory(exefs);
    if (File.Exists(Path.Combine(outDir, "romfs.bin"))) File.Delete(Path.Combine(outDir, "romfs.bin"));
    if (Directory.Exists(romfs)) Directory.Delete(romfs, true);
    Directory.CreateDirectory(romfs);
    if (Directory.Exists(Path.Combine(outDir, "aoc"))) Directory.Delete(Path.Combine(outDir, "aoc"), true);
}

static void PrepareNcaOutput(string outDir)
{
    Directory.CreateDirectory(outDir);
    File.WriteAllText(Path.Combine(outDir, Incomplete), "");
    string exefs = Path.Combine(outDir, "exefs"), romfs = Path.Combine(outDir, "romfs");
    if (Directory.Exists(exefs)) Directory.Delete(exefs, true);
    Directory.CreateDirectory(exefs);
    if (Directory.Exists(romfs)) Directory.Delete(romfs, true);
    if (File.Exists(Path.Combine(outDir, "romfs.bin"))) File.Delete(Path.Combine(outDir, "romfs.bin"));
    if (Directory.Exists(Path.Combine(outDir, "aoc"))) Directory.Delete(Path.Combine(outDir, "aoc"), true);
}

static string SafeJoin(string root, string relative)
{
    if (OperatingSystem.IsWindows() && relative.Contains(':'))
        throw new NupException($"the NUP has an unsafe path: {relative}");
    string full = Path.GetFullPath(Path.Combine(root, relative.Replace('/', Path.DirectorySeparatorChar)));
    string prefix = Path.GetFullPath(root) + Path.DirectorySeparatorChar;
    StringComparison cmp = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
    if (!full.StartsWith(prefix, cmp))
        throw new NupException($"the NUP has a path outside the game folder: {relative}");
    return full;
}

static void ExtractNupTree(IReadOnlyDictionary<string, (NupReader Reader, NupFile File)> map, string dest,
                           ImportProgress progress)
{
    var buf = new byte[1 << 20];
    Directory.CreateDirectory(dest);
    foreach (var (path, (reader, file)) in map.OrderBy(kv => kv.Key, StringComparer.Ordinal))
    {
        string target = SafeJoin(dest, path);
        Directory.CreateDirectory(Path.GetDirectoryName(target)!);
        using var input = reader.OpenFile(file);
        using var output = new FileStream(target, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20,
                                          FileOptions.SequentialScan);
        using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        ulong left = file.Size;
        while (left > 0)
        {
            int n = input.Read(buf, 0, (int)Math.Min((ulong)buf.Length, left));
            if (n <= 0) throw new NupException($"the .nup file {path} ended early");
            hash.AppendData(buf, 0, n);
            output.Write(buf, 0, n);
            left -= (ulong)n;
            progress.Add(n);
        }
        if (file.Size > 0 && !hash.GetHashAndReset().AsSpan().SequenceEqual(file.Sha256))
            throw new NupException($"the .nup file {path} is damaged (SHA-256 mismatch)");
    }
}

static List<(IStorage St, string Path)> OpenDlcImages(List<Nca> dlcs, string outDir, out long bytes)
{
    var images = new List<(IStorage St, string Path)>();
    bytes = 0;
    if (dlcs.Count > 0) Directory.CreateDirectory(Path.Combine(outDir, "aoc"));
    foreach (var d in dlcs)
    {
        var st = d.OpenStorage(NcaSectionType.Data, IntegrityCheckLevel.ErrorOnInvalid);
        st.GetSize(out long size).ThrowIfFailure();
        images.Add((st, Path.Combine(outDir, "aoc", $"{d.Header.TitleId:x16}.bin")));
        bytes += size;
    }
    return images;
}

static void WriteAddonImages(IReadOnlyList<(ulong TitleId, NupRomFs.Layout Layout)> nupAddons,
                             IReadOnlyList<(IStorage St, string Path)> dlcImages, string outDir, ImportProgress progress)
{
    if (nupAddons.Count + dlcImages.Count > 0) Directory.CreateDirectory(Path.Combine(outDir, "aoc"));
    foreach (var (titleId, layout) in nupAddons)
    {
        string path = Path.Combine(outDir, "aoc", $"{titleId:x16}.bin");
        using var output = File.Create(path + ".part");
        NupRomFs.Write(output, layout, n => progress.Add(checked((long)n)));
        output.Close();
        File.Move(path + ".part", path, true);
    }
    var buf = new byte[8 << 20];
    foreach (var (st, path) in dlcImages)
    {
        st.GetSize(out long size).ThrowIfFailure();
        using var f = File.Create(path + ".part");
        for (long off = 0; off < size; off += buf.Length)
        {
            int n = (int)Math.Min(buf.Length, size - off);
            st.Read(off, buf.AsSpan(0, n)).ThrowIfFailure();
            f.Write(buf, 0, n);
            progress.Add(n);
        }
        f.Close();
        File.Move(path + ".part", path, true);
    }
}

static void LogMainBuildId(string mainPath)
{
    if (!File.Exists(mainPath)) return;
    using var f = File.OpenRead(mainPath);
    var id = new byte[20];
    if (f.Length < 0x54 || f.Seek(0x40, SeekOrigin.Begin) != 0x40 || f.Read(id, 0, 20) != 20) return;
    Console.WriteLine($"main build ID {Convert.ToHexString(id).ToLowerInvariant()}");
}

internal sealed class ImportProgress
{
    private readonly long _total;
    private long _done, _reported;

    public ImportProgress(long total)
    {
        _total = total;
        Console.WriteLine($"progress 0 {total}");
    }

    public void Add(long n)
    {
        if (n <= 0) return;
        _done += n;
        if (_done - _reported >= (8 << 20) || _done >= _total)
        {
            _reported = _done;
            Console.WriteLine($"progress {_done} {_total}");
        }
    }
}
