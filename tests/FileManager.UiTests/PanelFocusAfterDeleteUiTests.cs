using System.Runtime.InteropServices;
using FileManager.UiTests.Infrastructure;
using NUnit.Framework;

namespace FileManager.UiTests;

/// <summary>
/// Reported defect: with a non-default (custom) column sort, deleting the last
/// listed file moves the highlight into the middle of the list. After such a
/// delete the highlight must always be on the (new) last item of the list.
/// </summary>
[TestFixture]
public sealed class PanelFocusAfterDeleteUiTests : FileOperationUiTestBase
{
    private const string SortDirectory = "sort-focus";
    private const string FocusProbeSentinel = "filemanager-focus-probe-sentinel";
    // Matches the settle delay the shared delete/copy fixtures use after each native panel gesture.
    private const int SettleMilliseconds = 750;

    private static void WaitFor(Func<bool> condition, string failure, int timeoutMilliseconds = 30_000)
    {
        var deadline = DateTime.UtcNow + TimeSpan.FromMilliseconds(timeoutMilliseconds);
        while (DateTime.UtcNow < deadline)
        {
            if (condition())
                return;
            Thread.Sleep(100);
        }
        Assert.Fail(failure);
    }

    protected override void SeedWorkspaceBeforeFileManagerStart(FileOperationWorkspace workspace)
    {
        // Each column sort must put a different file at the bottom of the list, so a
        // focus restore that secretly relies on name order cannot pass by accident.
        // The default time sorting lists older entries last ("newer on top" is off)
        // and the size sorting ascends, which keeps both orders name-independent.
        var directory = workspace.SourcePath(SortDirectory);
        Directory.CreateDirectory(directory);
        SeedFile(directory, "alpha.bat", 500, new DateTime(2024, 5, 1, 12, 0, 0, DateTimeKind.Utc));
        SeedFile(directory, "beta.txt", 1100, new DateTime(2024, 2, 1, 12, 0, 0, DateTimeKind.Utc));
        SeedFile(directory, "gamma.ini", 200, new DateTime(2024, 3, 1, 12, 0, 0, DateTimeKind.Utc));
        SeedFile(directory, "delta.doc", 1200, new DateTime(2024, 4, 1, 12, 0, 0, DateTimeKind.Utc));
        SeedFile(directory, "zeta.tmp", 900, new DateTime(2024, 1, 1, 12, 0, 0, DateTimeKind.Utc));
    }

    private static void SeedFile(string directory, string name, int length, DateTime lastWriteUtc)
    {
        var path = Path.Combine(directory, name);
        File.WriteAllBytes(path, new byte[length]);
        File.SetLastWriteTimeUtc(path, lastWriteUtc);
    }

    // sortToggles: 0 keeps the default name-ascending listing, 1 selects the column
    // ascending (or reverses the name sorting), 2 additionally reverses the column.
    [TestCase(0, 0, "zeta.tmp", "gamma.ini")] // name ascending (control case)
    [TestCase(NativeCommands.SortByName, 1, "alpha.bat", "beta.txt")] // name descending
    [TestCase(NativeCommands.SortByExtension, 1, "beta.txt", "zeta.tmp")] // extension ascending
    [TestCase(NativeCommands.SortByExtension, 2, "alpha.bat", "delta.doc")] // extension descending
    [TestCase(NativeCommands.SortBySize, 1, "delta.doc", "beta.txt")] // size ascending
    [TestCase(NativeCommands.SortBySize, 2, "gamma.ini", "alpha.bat")] // size descending
    [TestCase(NativeCommands.SortByTime, 1, "alpha.bat", "delta.doc")] // time ascending
    [TestCase(NativeCommands.SortByTime, 2, "zeta.tmp", "beta.txt")] // time descending
    public void Deleting_the_last_listed_file_keeps_the_highlight_on_the_new_last_item(
        int sortCommand, int sortToggles, string focusedName, string expectedNameAfterDelete)
    {
        EnterSortDirectory();

        // The native sort command re-sorts the active panel synchronously; repeating it reverses.
        for (int i = 0; i < sortToggles; i++)
        {
            NativeCommands.ExecuteSynchronously(NativeMainWindowHandle, sortCommand);
            Thread.Sleep(SettleMilliseconds);
        }

        // End is the user gesture that puts the caret on the last listed item without
        // leaving quick-search state behind.
        var list = FindPanelList(left: true);
        NativeCommands.ActivateFilePanel(list.Properties.NativeWindowHandle.Value);
        NativeCommands.PressEnd(list.Properties.NativeWindowHandle.Value);
        Thread.Sleep(SettleMilliseconds);

        // Validate the pre-state: the caret really is on the expected bottom item, so
        // a wrong sort-order assumption cannot turn the final assertion into a false pass.
        Assert.That(ProbeFocusedPanelName(), Is.EqualTo(focusedName),
            "End did not focus the expected bottom file under this column sort.");

        // An empty selection makes Delete act on the focused item, matching a user
        // who clicks the last file and presses Del.
        NativeCommands.Execute(NativeMainWindowHandle, NativeCommands.DeleteFiles);
        ConfirmDeleteIfPrompted();
        WaitForFileSystem(() => !File.Exists(Workspace.SourcePath(Path.Combine(SortDirectory, focusedName))),
            "Delete did not remove the focused last file.");

        // The caret cannot be probed meaningfully before the posted refresh replaces
        // the listing, so poll until the probe stops reporting the deleted name.
        string? observed = null;
        var deadline = DateTime.UtcNow + TimeSpan.FromSeconds(20);
        while (DateTime.UtcNow < deadline)
        {
            observed = ProbeFocusedPanelName();
            if (observed != null && observed != focusedName)
                break;
            Thread.Sleep(200);
        }

        Assert.That(observed, Is.EqualTo(expectedNameAfterDelete),
            "Deleting the last listed file must move the highlight to the last item of the refreshed list.");
    }

    private void EnterSortDirectory()
    {
        ActivateSourcePanel();
        NativeCommands.Execute(NativeMainWindowHandle, NativeCommands.ChangeDirectory);
        var changeDir = WaitForOperationDialog(NativeCommands.ChangeDirectory);
        SetDialogPath(changeDir, Workspace.SourcePath(SortDirectory));
        CloseDialog(changeDir, commit: true);
        WaitForMainWindowTitleContaining(SortDirectory,
            "Change Directory did not enter the seeded sort-focus folder.");
    }

    private string? ProbeFocusedPanelName()
    {
        // Seed the clipboard with a sentinel so a failed or skipped copy is
        // distinguishable from a real focused name, then let CM_CLIPCOPYNAME
        // overwrite it from the active panel.
        SeedClipboard(FocusProbeSentinel);
        var deadline = DateTime.UtcNow + TimeSpan.FromSeconds(3);
        do
        {
            // Let the copy command finish before opening the clipboard to read it.
            // If another process held it during the copy, retry the command without moving the caret.
            NativeCommands.ExecuteSynchronously(NativeMainWindowHandle, NativeCommands.ClipCopyName);
            var text = TryReadClipboard();
            if (text != null && text != FocusProbeSentinel)
                return text;
            Thread.Sleep(100);
        }
        while (DateTime.UtcNow < deadline);
        return null;
    }

    private void SeedClipboard(string text)
    {
        WaitFor(() => OpenClipboard(NativeMainWindowHandle), "Cannot seed the clipboard.");
        try
        {
            var memory = GlobalAlloc(2 /* GMEM_MOVEABLE */, (nuint)((text.Length + 1) * 2));
            Assert.That(memory, Is.Not.EqualTo(0));
            var pointer = GlobalLock(memory);
            Marshal.Copy((text + '\0').ToCharArray(), 0, pointer, text.Length + 1);
            GlobalUnlock(memory);
            Assert.That(EmptyClipboard(), Is.True);
            Assert.That(SetClipboardData(13 /* CF_UNICODETEXT */, memory), Is.Not.EqualTo(0));
        }
        finally { CloseClipboard(); }
    }

    private static string? TryReadClipboard()
    {
        if (!OpenClipboard(0))
            return null;
        try
        {
            var memory = GetClipboardData(13 /* CF_UNICODETEXT */);
            if (memory == 0)
                return null;
            var pointer = GlobalLock(memory);
            try { return Marshal.PtrToStringUni(pointer); }
            finally { if (pointer != 0) GlobalUnlock(memory); }
        }
        finally { CloseClipboard(); }
    }

    [DllImport("user32.dll")] private static extern bool OpenClipboard(nint owner);
    [DllImport("user32.dll")] private static extern bool CloseClipboard();
    [DllImport("user32.dll")] private static extern bool EmptyClipboard();
    [DllImport("user32.dll")] private static extern nint GetClipboardData(uint format);
    [DllImport("user32.dll")] private static extern nint SetClipboardData(uint format, nint memory);
    [DllImport("kernel32.dll")] private static extern nint GlobalAlloc(uint flags, nuint bytes);
    [DllImport("kernel32.dll")] private static extern nint GlobalLock(nint memory);
    [DllImport("kernel32.dll")] private static extern bool GlobalUnlock(nint memory);
}
