using System.Net;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using FileManager.UiTests.Infrastructure;
using NUnit.Framework;

namespace FileManager.UiTests;

/// <summary>
/// End-to-end validation of the headless FTP automation driver (mcp-spec.md
/// C.4.3 / Phase 3) through the real application and the real MCP protocol. A
/// throwaway loopback FTP server stands in for a real host; the ftp plug-in seeds
/// an anonymous bookmark for it at startup (FILEMANAGER_UI_FTP_BOOKMARK, honoured
/// only under FILEMANAGER_UI_ISOLATED); the MCP server is started through its
/// Plugins-menu command; and the test drives ftp_list_bookmarks + ftp_list over
/// MCP-over-HTTP. This exercises the entire UI-less path: MCP transport -> engine
/// tool -> handle-based bridge -> v3 ABI -> the operation engine's connect / login
/// / CWD / LIST / parse pipeline (reused with a list callback that enqueues no
/// transfer) -> back across the ABI as directory entries. No credentials ever
/// cross the boundary (anonymous), matching the security contract.
///
/// Categorised UI (like McpServerUiTests), NOT LiveFtp: the LiveFtp category is
/// reserved for the external, credentialed FTPS server lane (MojeRzeczyFtpsUiTests),
/// which CI excludes because it needs secrets and outbound connectivity. This case
/// is fully self-contained (in-process 127.0.0.1 loopback, anonymous, deterministic),
/// so it belongs in the ordinary UI suite the main gate runs, giving the MCP FTP
/// path real CI coverage. Leaving it in LiveFtp also made NUnit record the sole
/// [Explicit] external test as NotExecuted under the category filter (a non-explicit
/// sibling in the same category suppresses the explicit test), which the harness
/// flags as an unexpected ignore.
/// </summary>
[TestFixture]
[NonParallelizable]
[Category("UI")]
public sealed class LiveFtpMcpUiTests : FileOperationUiTestBase
{
    // Plug-in menu commands (src/plugins/mcpsrv/mcpsrv.h).
    private const int CmdStart = 1;
    private const int CmdStop = 2;
    private const int IdOk = 1;
    private const string PluginDll = "mcpsrv.spl";

    private const string BookmarkName = "MCP Loopback FTP";
    private const int DirectoryAttr = 0x10; // FILE_ATTRIBUTE_DIRECTORY, as the bridge sets for a dir entry

    private static readonly Regex EndpointPattern = new(@"http://127\.0\.0\.1:(\d{1,5})", RegexOptions.Compiled);
    private static readonly Regex TokenPattern = new(@"\b[0-9a-f]{64}\b", RegexOptions.Compiled);

    private static readonly byte[] ReadmeBytes = Encoding.ASCII.GetBytes("headless listing fixture payload");

    [Test]
    public async Task Ftp_list_returns_the_loopback_directory_over_mcp()
    {
        // A real directory the loopback server serves: one file (known size) and
        // one subdirectory, so the listing exercises both entry kinds.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        File.WriteAllBytes(Path.Combine(contentRoot, "readme.txt"), ReadmeBytes);
        Directory.CreateDirectory(Path.Combine(contentRoot, "logs"));

        await using var server = new LoopbackFtpServer(contentRoot);

        // Restart the app with the bookmark env var set BEFORE ftp.spl loads, so
        // its LoadConfiguration seeds the anonymous loopback bookmark at startup.
        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
        });

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            // The bookmark is seeded at plug-in load; poll briefly so the test does
            // not depend on the exact load ordering relative to the MCP start.
            int handle = WaitForLoopbackBookmarkHandle(client, server.Port);

            var result = client.CallTool("ftp_list", new { handle, remotePath = "/" }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK),
                        $"ftp_list was not answered (handle={handle}). {client.DescribeLastExchange()} " +
                        $"Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(IsError(result), Is.False,
                        $"ftp_list reported an error: {ToolCode(result)} ({RawText(result)}). " +
                        $"Server connections={server.ConnectionCount}, received: [{string.Join(" | ", server.Commands)}]. " +
                        $"{client.DescribeLastExchange()}");

            var entries = Entries(result);
            var byName = entries.ToDictionary(e => e.Name, StringComparer.Ordinal);

            Assert.That(byName.ContainsKey("readme.txt"), Is.True,
                        $"The listing did not include the seeded file. Names: {string.Join(", ", byName.Keys)}.");
            Assert.That(byName.ContainsKey("logs"), Is.True,
                        $"The listing did not include the seeded directory. Names: {string.Join(", ", byName.Keys)}.");

            var file = byName["readme.txt"];
            Assert.That(file.Attrs & DirectoryAttr, Is.EqualTo(0), "The file entry was flagged as a directory.");
            Assert.That(file.Size, Is.EqualTo(ReadmeBytes.Length), "The file entry size did not match the fixture.");

            var directory = byName["logs"];
            Assert.That(directory.Attrs & DirectoryAttr, Is.Not.EqualTo(0), "The directory entry was not flagged as a directory.");

            // The server actually received a LIST (the driver drove the engine, not a cache).
            Assert.That(server.Commands.Any(c => c.StartsWith("LIST", StringComparison.Ordinal)), Is.True,
                        "The loopback server never received a LIST command.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_list_and_fs_delete_operate_on_the_loopback_over_ftp_urls()
    {
        // A directory with a file to list, a subdirectory, and a throwaway file to
        // delete, so one app session exercises both ftp: fs_list routing and the
        // guarded ftp: fs_delete path (T3.2) end to end over MCP.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        File.WriteAllBytes(Path.Combine(contentRoot, "readme.txt"), ReadmeBytes);
        Directory.CreateDirectory(Path.Combine(contentRoot, "logs"));
        var deletePath = Path.Combine(contentRoot, "deleteme.txt");
        File.WriteAllBytes(deletePath, ReadmeBytes);

        await using var server = new LoopbackFtpServer(contentRoot);

        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
        });

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            // Gate on the seeded bookmark so the host:port the ftp: URL carries can
            // resolve to it; the handle itself is unused (fs_* address by URL).
            WaitForLoopbackBookmarkHandle(client, server.Port);
            string root = $"ftp://127.0.0.1:{server.Port}/";

            // fs_list over an ftp: URL resolves the bookmark by host:port and lists.
            var listed = client.CallTool("fs_list", new { path = root }, out var listStatus);
            Assert.That(listStatus, Is.EqualTo(HttpStatusCode.OK),
                        $"fs_list(ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(listed), Is.False,
                        $"fs_list(ftp) reported an error: {ToolCode(listed)} ({RawText(listed)}). " +
                        $"Server received: [{string.Join(" | ", server.Commands)}].");
            var names = Entries(listed).Select(e => e.Name).ToHashSet(StringComparer.Ordinal);
            Assert.That(names, Does.Contain("readme.txt"), $"fs_list(ftp) missed the file. Names: {string.Join(", ", names)}.");
            Assert.That(names, Does.Contain("logs"), "fs_list(ftp) missed the subdirectory.");
            Assert.That(names, Does.Contain("deleteme.txt"), "fs_list(ftp) missed the file to delete.");

            // fs_delete over an ftp: URL removes one remote file; the guard is
            // required (same allowDelete:true contract as a disk delete).
            var deleted = client.CallTool("fs_delete", new { path = root + "deleteme.txt", allowDelete = true }, out var delStatus);
            Assert.That(delStatus, Is.EqualTo(HttpStatusCode.OK),
                        $"fs_delete(ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(deleted), Is.False,
                        $"fs_delete(ftp) reported an error: {ToolCode(deleted)} ({RawText(deleted)}). " +
                        $"Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(StructuredFlag(deleted, "deleted"), Is.True, "fs_delete(ftp) did not report deleted:true.");
            Assert.That(server.Commands.Any(c => c.StartsWith("DELE", StringComparison.Ordinal)), Is.True,
                        "The loopback server never received a DELE command.");
            Assert.That(File.Exists(deletePath), Is.False, "The remote delete did not remove the backing file.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    // ------------------------------------------------------------ MCP result helpers

    private static bool StructuredFlag(JsonElement result, string name) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("structuredContent", out var s) &&
        s.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.True;

    private static bool IsError(JsonElement result) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("isError", out var e) && e.ValueKind == JsonValueKind.True;

    private static string ToolCode(JsonElement result) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("code", out var c) && c.ValueKind == JsonValueKind.String
            ? c.GetString() ?? string.Empty
            : string.Empty;

    private static string RawText(JsonElement result)
    {
        if (result.ValueKind == JsonValueKind.Object &&
            result.TryGetProperty("content", out var content) && content.ValueKind == JsonValueKind.Array &&
            content.GetArrayLength() > 0 &&
            content[0].TryGetProperty("text", out var text) && text.ValueKind == JsonValueKind.String)
            return text.GetString() ?? string.Empty;
        return string.Empty;
    }

    private sealed record FtpEntry(string Name, long Size, int Attrs);

    private static IReadOnlyList<FtpEntry> Entries(JsonElement result)
    {
        var list = new List<FtpEntry>();
        if (result.ValueKind == JsonValueKind.Object &&
            result.TryGetProperty("structuredContent", out var structured) &&
            structured.TryGetProperty("entries", out var entries) && entries.ValueKind == JsonValueKind.Array)
        {
            foreach (var entry in entries.EnumerateArray())
            {
                var name = entry.TryGetProperty("name", out var n) ? n.GetString() ?? string.Empty : string.Empty;
                long size = entry.TryGetProperty("size", out var s) && s.ValueKind == JsonValueKind.Number ? s.GetInt64() : 0;
                int attrs = entry.TryGetProperty("attrs", out var a) && a.ValueKind == JsonValueKind.Number ? a.GetInt32() : 0;
                list.Add(new FtpEntry(name, size, attrs));
            }
        }
        return list;
    }

    /// <summary>Polls ftp_list_bookmarks until the seeded loopback bookmark (matched
    /// by its dynamic port) is present and returns its handle.</summary>
    private int WaitForLoopbackBookmarkHandle(McpLoopbackClient client, int port)
    {
        var deadline = DateTime.UtcNow + TimeSpan.FromSeconds(30);
        string lastSeen = "<none>";
        while (DateTime.UtcNow < deadline)
        {
            var result = client.CallTool("ftp_list_bookmarks", new { }, out var status);
            if (status == HttpStatusCode.OK && !IsError(result) &&
                result.TryGetProperty("structuredContent", out var structured) &&
                structured.TryGetProperty("bookmarks", out var bookmarks) && bookmarks.ValueKind == JsonValueKind.Array)
            {
                lastSeen = string.Join(", ", bookmarks.EnumerateArray()
                    .Select(b => (b.TryGetProperty("name", out var nm) ? nm.GetString() : "?") + ":" +
                                 (b.TryGetProperty("port", out var pt) ? pt.GetInt32() : -1)));
                foreach (var bookmark in bookmarks.EnumerateArray())
                {
                    bool portMatch = bookmark.TryGetProperty("port", out var p) && p.ValueKind == JsonValueKind.Number && p.GetInt32() == port;
                    bool nameMatch = bookmark.TryGetProperty("name", out var nm2) && nm2.GetString() == BookmarkName;
                    if ((portMatch || nameMatch) && bookmark.TryGetProperty("handle", out var h) && h.ValueKind == JsonValueKind.Number)
                        return h.GetInt32();
                }
            }
            Thread.Sleep(250);
        }
        Assert.Fail($"The seeded loopback bookmark (port {port}) never appeared via ftp_list_bookmarks. Last seen: {lastSeen}.");
        return 0;
    }

    // ------------------------------------------------------------ MCP menu lifecycle

    private static void RequireMcpPluginRuntime()
    {
        var runtimeRoot = Path.GetDirectoryName(UiTestSettings.ExecutablePath) ?? string.Empty;
        var requiredFiles = new[]
        {
            Path.Combine(runtimeRoot, "plugins", "mcpsrv", "mcpsrv.spl"),
            Path.Combine(runtimeRoot, "plugins", "mcpsrv", "lang", "english.slg"),
        };
        var missingFiles = requiredFiles.Where(path => !File.Exists(path)).ToArray();
        Assert.That(missingFiles, Is.Empty,
                    $"MCP FTP UI tests require the plug-in beside the executable under test. Missing: {string.Join(", ", missingFiles)}");
    }

    private void InvokeMcp(int pluginCommand, string commandName)
    {
        RequireMcpPluginRuntime();
        NativeCommands.Execute(NativeMainWindowHandle, WaitForPluginCommand(PluginDll, pluginCommand, commandName));
    }

    private (string Endpoint, string Token) StartServer()
    {
        InvokeMcp(CmdStart, "Start Server");
        var messageBox = WaitForTopLevel(handle => EndpointPattern.IsMatch(NativeCommands.GetDialogText(handle)),
                                         30_000, "The server start confirmation did not appear.");
        var text = NativeCommands.GetDialogText(messageBox);
        var endpointMatch = EndpointPattern.Match(text);
        var tokenMatch = TokenPattern.Match(text);
        Assert.That(endpointMatch.Success, Is.True, "The start message did not contain a loopback endpoint.");
        Assert.That(tokenMatch.Success, Is.True, "The start message did not contain a session token.");
        NativeCommands.PostDialogButtonClick(messageBox, IdOk);
        return (endpointMatch.Value, tokenMatch.Value);
    }

    private void StopServer()
    {
        InvokeMcp(CmdStop, "Stop Server");
        var messageBox = WaitForTopLevel(handle =>
        {
            var text = NativeCommands.GetDialogText(handle);
            return text.Contains("MCP server stopped", StringComparison.Ordinal) ||
                   text.Contains("not running", StringComparison.Ordinal);
        }, 30_000, "The server stop confirmation did not appear.");
        NativeCommands.PostDialogButtonClick(messageBox, IdOk);
    }

    private nint WaitForTopLevel(Func<nint, bool> predicate, int timeoutMilliseconds, string failure)
    {
        var deadline = DateTime.UtcNow + TimeSpan.FromMilliseconds(timeoutMilliseconds);
        while (DateTime.UtcNow < deadline)
        {
            foreach (var handle in NativeCommands.GetTopLevelWindows(Application.ProcessId))
                if (handle != NativeMainWindowHandle && SafePredicate(predicate, handle))
                    return handle;
            Thread.Sleep(100);
        }
        Assert.Fail(failure + " Open windows: " + string.Join(", ", NativeCommands.GetTopLevelWindowTitles(Application.ProcessId)));
        return 0;
    }

    private static bool SafePredicate(Func<nint, bool> predicate, nint handle)
    {
        try { return predicate(handle); }
        catch (Exception ex) when (ex is System.Runtime.InteropServices.COMException or FlaUI.Core.Exceptions.ElementNotAvailableException)
        {
            return false;
        }
    }

    private static void TryDelete(string directory)
    {
        try { Directory.Delete(directory, recursive: true); } catch { /* best effort under the sandbox root */ }
    }
}
