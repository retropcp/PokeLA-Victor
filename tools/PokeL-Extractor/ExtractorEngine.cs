using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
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
using Path = System.IO.Path;
using TimeSpan = System.TimeSpan;

namespace PokeLExtractor;

public enum LogType
{
    Info,
    Success,
    Warning,
    Error
}

public class ProgressInfo
{
    public long BytesDone { get; set; }
    public long TotalBytes { get; set; }
    public double Percentage => TotalBytes > 0 ? (double)BytesDone / TotalBytes * 100.0 : 0.0;
    public double SpeedMBs { get; set; }
    public string Operation { get; set; } = "";
    public TimeSpan Eta { get; set; }
}

public class ExtractorEngine
{
    public event Action<LogType, string>? OnLog;
    public event Action<ProgressInfo>? OnProgress;

    public async Task<bool> ExtractAsync(
        KeySet keySet, 
        string outDir, 
        List<SwitchPackageInfo> packages, 
        CancellationToken ct)
    {
        return await Task.Run(() =>
        {
            try
            {
                OnLog?.Invoke(LogType.Info, "Starting extraction...");

                if (keySet.HeaderKey.IsZeros())
                {
                    OnLog?.Invoke(LogType.Error, "The header_key in prod.keys is invalid or missing.");
                    return false;
                }

                var selectedPkgs = packages.Where(p => p.IsSelected).ToList();
                if (selectedPkgs.Count == 0)
                {
                    OnLog?.Invoke(LogType.Warning, "No packages selected.");
                    return false;
                }

                Directory.CreateDirectory(outDir);

                // Collect NCAs from the selected packages.
                var ncas = new List<(Nca nca, string name, string pkgPath)>();
                var openStorages = new List<LocalStorage>();

                try
                {
                    foreach (var pkg in selectedPkgs)
                    {
                        ct.ThrowIfCancellationRequested();
                        OnLog?.Invoke(LogType.Info, $"Reading {pkg.FileName} ({pkg.TypeDescription})...");

                        var st = new LocalStorage(pkg.FilePath, FileAccess.Read);
                        openStorages.Add(st);
                        IFileSystem fs;

                        if (PackageScanner.IsXci(st))
                        {
                            var xci = new Xci(keySet, st);
                            if (!xci.HasPartition(XciPartitionType.Secure))
                            {
                                OnLog?.Invoke(LogType.Warning, $"Skipping {pkg.FileName} because the secure partition is missing.");
                                continue;
                            }
                            fs = xci.OpenPartition(XciPartitionType.Secure);
                        }
                        else
                        {
                            var pfs = new PartitionFileSystem();
                            if (pfs.Initialize(st).IsFailure())
                            {
                                OnLog?.Invoke(LogType.Warning, $"Could not read the NSP container for {pkg.FileName}.");
                                continue;
                            }
                            fs = pfs;
                        }

                        // Register tickets.
                        foreach (var e in fs.EnumerateEntries("/", "*.tik"))
                        {
                            using var f = new UniqueRef<IFile>();
                            if (fs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).IsSuccess())
                            {
                                var t = new Ticket(f.Get.AsStream());
                                var key = t.GetTitleKey(keySet);
                                if (key != null)
                                {
                                    keySet.ExternalKeySet.Add(new RightsId(t.RightsId), new AccessKey(key));
                                    OnLog?.Invoke(LogType.Success, $"Registered the title key from the ticket ({Convert.ToHexString(t.RightsId)}).");
                                }
                            }
                        }

                        foreach (var e in fs.EnumerateEntries("/", "*.nca"))
                        {
                            var f = new UniqueRef<IFile>();
                            if (fs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).IsSuccess())
                            {
                                try
                                {
                                    var nca = new Nca(keySet, f.Release().AsStorage());
                                    ncas.Add((nca, $"{pkg.FileName}/{e.Name}", pkg.FilePath));
                                }
                                catch (Exception ex)
                                {
                                    OnLog?.Invoke(LogType.Warning, $"Could not open NCA {e.Name}. {ex.Message}");
                                }
                            }
                        }
                    }

                    // Identify the base game, update and DLC.
                    ulong targetBaseId = selectedPkgs.First().BaseTitleId;
                    Nca? baseNca = null;
                    Nca? updateNca = null;
                    var dlcNcas = new List<Nca>();

                    foreach (var (nca, name, _) in ncas)
                    {
                        ulong tid = nca.Header.TitleId;
                        if ((tid & ~0x1FFFUL) != targetBaseId) continue;

                        if (nca.Header.ContentType == NcaContentType.Program)
                        {
                            if (PackageScanner.IsPatch(nca) || (tid & 0x1FFFUL) == 0x800)
                            {
                                updateNca = nca;
                                OnLog?.Invoke(LogType.Success, $"Found update NCA for title {tid:x16}");
                            }
                            else if (tid == targetBaseId)
                            {
                                baseNca = nca;
                                OnLog?.Invoke(LogType.Success, $"Found base game NCA for title {tid:x16}");
                            }
                        }
                        else if (nca.Header.ContentType == NcaContentType.PublicData)
                        {
                            dlcNcas.Add(nca);
                            OnLog?.Invoke(LogType.Success, $"Found DLC NCA for title {tid:x16}");
                        }
                    }

                    if (baseNca == null)
                    {
                        OnLog?.Invoke(LogType.Error, "No base game found in the selected packages.");
                        return false;
                    }

                    // Validate title keys.
                    foreach (var n in new[] { baseNca, updateNca }.Concat(dlcNcas))
                    {
                        if (n != null && n.Header.HasRightsId && !keySet.ExternalKeySet.Contains(new RightsId(n.Header.RightsId)))
                        {
                            OnLog?.Invoke(LogType.Error, $"Missing title key for {n.Header.TitleId:x16}. Place title.keys in the game folder.");
                            return false;
                        }
                    }

                    // Extract ExeFS.
                    ct.ThrowIfCancellationRequested();
                    string exefsDir = Path.Combine(outDir, "exefs");
                    Directory.CreateDirectory(exefsDir);
                    var codeNca = updateNca ?? baseNca;
                    string codeSource = updateNca != null ? "Update" : "Base game";

                    OnLog?.Invoke(LogType.Info, $"Extracting executable code (exefs/) from {codeSource}...");

                    using (var exefs = codeNca.OpenFileSystem(NcaSectionType.Code, IntegrityCheckLevel.None))
                    {
                        foreach (var e in exefs.EnumerateEntries("/", "*"))
                        {
                            ct.ThrowIfCancellationRequested();
                            using var f = new UniqueRef<IFile>();
                            exefs.OpenFile(ref f.Ref, e.FullPath.ToU8Span(), OpenMode.Read).ThrowIfFailure();
                            f.Get.GetSize(out long sz).ThrowIfFailure();
                            var data = new byte[sz];
                            f.Get.Read(out _, 0, data).ThrowIfFailure();
                            File.WriteAllBytes(Path.Combine(exefsDir, e.Name), data);
                            OnLog?.Invoke(LogType.Info, $"  -> exefs/{e.Name} ({SwitchPackageInfo.FormatBytes(sz)})");
                        }
                    }
                    OnLog?.Invoke(LogType.Success, "ExeFS extracted.");

                    // Prepare RomFS and DLC file systems.
                    string romfsDir = Path.Combine(outDir, "romfs");
                    Directory.CreateDirectory(romfsDir);

                    var filesystemsToExtract = new List<(IFileSystem fs, string desc)>();

                    if (updateNca != null)
                    {
                        OnLog?.Invoke(LogType.Info, "Mounting the base game and update 1.1.1 together using BKTR...");
                        filesystemsToExtract.Add((baseNca.OpenFileSystemWithPatch(updateNca, NcaSectionType.Data, IntegrityCheckLevel.None),
                                                  "RomFS (Base + Update)"));
                    }
                    else
                    {
                        OnLog?.Invoke(LogType.Info, "Mounting the base RomFS without an update...");
                        filesystemsToExtract.Add((baseNca.OpenFileSystem(NcaSectionType.Data, IntegrityCheckLevel.None),
                                                  "Base RomFS"));
                    }

                    // Overlay DLC in title ID order.
                    if (dlcNcas.Count > 0)
                    {
                        var sortedDlcs = dlcNcas.OrderBy(d => d.Header.TitleId).ToList();
                        foreach (var d in sortedDlcs)
                        {
                            try
                            {
                                if (d.CanOpenSection(NcaSectionType.Data))
                                {
                                    OnLog?.Invoke(LogType.Info, $"Mounting DLC {d.Header.TitleId:x16}...");
                                    filesystemsToExtract.Add((d.OpenFileSystem(NcaSectionType.Data, IntegrityCheckLevel.None),
                                                              $"DLC {d.Header.TitleId:x16}"));
                                }
                            }
                            catch (Exception ex)
                            {
                                OnLog?.Invoke(LogType.Warning, $"Could not open the data partition for DLC {d.Header.TitleId:x16}. {ex.Message}");
                            }
                        }
                    }

                    // Count files and bytes for the progress bar.
                    OnLog?.Invoke(LogType.Info, "Indexing RomFS files to track progress...");
                    long totalBytes = 0;
                    int totalFiles = 0;
                    var extractTasks = new List<(IFileSystem fs, DirectoryEntryEx entry)>();

                    foreach (var (fs, desc) in filesystemsToExtract)
                    {
                        ct.ThrowIfCancellationRequested();
                        foreach (var entry in fs.EnumerateEntries("/", "*", SearchOptions.RecurseSubdirectories))
                        {
                            if (entry.Type == DirectoryEntryType.File)
                            {
                                totalBytes += entry.Size;
                                totalFiles++;
                                extractTasks.Add((fs, entry));
                            }
                        }
                    }

                    OnLog?.Invoke(LogType.Info, $"Found {totalFiles} files ({SwitchPackageInfo.FormatBytes(totalBytes)})");

                    // Stream files and report progress, speed and time remaining.
                    long doneBytes = 0;
                    int fileIndex = 0;
                    var buf = new byte[4 << 20]; // 4 MiB per block
                    var sw = Stopwatch.StartNew();
                    long lastDone = 0;
                    var lastTime = sw.Elapsed;

                    foreach (var (fs, entry) in extractTasks)
                    {
                        ct.ThrowIfCancellationRequested();
                        fileIndex++;

                        string rel = entry.FullPath.TrimStart('/');
                        string targetPath = Path.Combine(romfsDir, rel.Replace('/', Path.DirectorySeparatorChar));
                        string? dir = Path.GetDirectoryName(targetPath);
                        if (dir != null && !Directory.Exists(dir))
                        {
                            Directory.CreateDirectory(dir);
                        }

                        using var f = new UniqueRef<IFile>();
                        var res = fs.OpenFile(ref f.Ref, entry.FullPath.ToU8Span(), OpenMode.Read);
                        if (res.IsFailure())
                        {
                            OnLog?.Invoke(LogType.Warning, $"Could not read romfs/{rel}. {res.ToString()}");
                            continue;
                        }

                        f.Get.GetSize(out long fileSize).ThrowIfFailure();

                        using (var outStream = File.Create(targetPath))
                        {
                            long offset = 0;
                            while (offset < fileSize)
                            {
                                ct.ThrowIfCancellationRequested();
                                int toRead = (int)Math.Min(buf.Length, fileSize - offset);
                                f.Get.Read(out long bytesRead, offset, buf.AsSpan(0, toRead)).ThrowIfFailure();
                                if (bytesRead <= 0) break;

                                outStream.Write(buf, 0, (int)bytesRead);
                                offset += bytesRead;
                                doneBytes += bytesRead;

                                var now = sw.Elapsed;
                                var dt = (now - lastTime).TotalSeconds;
                                double speedMBs = 0;
                                if (dt >= 0.5)
                                {
                                    speedMBs = (doneBytes - lastDone) / (1024.0 * 1024.0) / dt;
                                    lastDone = doneBytes;
                                    lastTime = now;
                                }

                                TimeSpan eta = speedMBs > 0
                                    ? TimeSpan.FromSeconds((totalBytes - doneBytes) / (speedMBs * 1024 * 1024))
                                    : TimeSpan.Zero;

                                OnProgress?.Invoke(new ProgressInfo
                                {
                                    BytesDone = doneBytes,
                                    TotalBytes = totalBytes,
                                    SpeedMBs = speedMBs,
                                    Operation = $"[{fileIndex}/{totalFiles}] romfs/{rel}",
                                    Eta = eta
                                });
                            }
                        }

                        if (fileIndex % 100 == 0 || fileIndex == totalFiles)
                        {
                            OnLog?.Invoke(LogType.Info, $"Extracting [{fileIndex}/{totalFiles}] romfs/{rel} ({SwitchPackageInfo.FormatBytes(fileSize)})");
                        }
                    }

                    // Release file systems.
                    foreach (var (fs, _) in filesystemsToExtract)
                    {
                        fs.Dispose();
                    }

                    sw.Stop();
                    OnLog?.Invoke(LogType.Success, $"Finished in {sw.Elapsed.TotalSeconds:F1} seconds.");
                    OnLog?.Invoke(LogType.Success, $"Files ready for PokeLA-Victor in {outDir}");

                    OnProgress?.Invoke(new ProgressInfo
                    {
                        BytesDone = totalBytes,
                        TotalBytes = totalBytes,
                        SpeedMBs = 0,
                        Operation = "Done",
                        Eta = TimeSpan.Zero
                    });

                    return true;
                }
                finally
                {
                    foreach (var s in openStorages) s.Dispose();
                }
            }
            catch (OperationCanceledException)
            {
                OnLog?.Invoke(LogType.Warning, "Extraction canceled.");
                return false;
            }
            catch (Exception ex)
            {
                OnLog?.Invoke(LogType.Error, $"Extraction failed. {ex.Message}");
                return false;
            }
        });
    }
}
