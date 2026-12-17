// SPDX-License-Identifier: Apache-2.0
// Host-only adapter to the separately fetched, pinned MIT journal implementation.
using DiscUtils.Ntfs.Journal;
using var file = File.Open(args[0], FileMode.Open, FileAccess.ReadWrite, FileShare.None);
var layout = JournalVolumeLayout.Read(file);
var storage = LogFileStorage.Open(file, layout);
var log = LfsLog.Open(storage, out var kind);
Console.WriteLine($"kind={kind} recovery={log?.Restart.RequiresRecovery}");
if (log == null || !log.Restart.RequiresRecovery) throw new Exception("expected a dirty log");
var analysis = NtfsLogAnalysis.Run(log, layout);
var replay = new NtfsLogReplayer(file, layout, analysis);
replay.Redo();
replay.Undo();
var pages = replay.Pages.Commit();
Console.WriteLine($"records={analysis.RecordsAfterCheckpoint} redo={replay.RedoneRecords} undo={replay.UndoneRecords} clusters={pages.Count}");
bool allowUndo = args.Length > 2 && args[2] == "allow-undo";
if (replay.RedoneRecords == 0 || (!allowUndo && (replay.UndoneRecords != 0 || replay.UndoneTransactions != 0)))
    throw new Exception("expected a committed redo-only transaction");
Directory.CreateDirectory(args[1]);
foreach (var page in pages)
{
    File.WriteAllBytes(Path.Combine(args[1], $"{page.Key}.bin"), page.Value);
    file.Position = page.Key * layout.BytesPerCluster;
    file.Write(page.Value);
}
file.Flush(true);
