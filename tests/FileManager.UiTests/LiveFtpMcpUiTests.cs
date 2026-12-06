using System.Net;
using System.Text;
using System.Text.Json;
using FileManager.UiTests.Infrastructure;
using NUnit.Framework;

namespace FileManager.UiTests;

/// <summary>
/// End-to-end validation of the headless FTP automation driver (mcp-spec.md
/// C.4.3 / Phase 3) through the real application and the real MCP protocol. A
/// throwaway loopback FTP server stands in for a real host; the ftp plug-in seeds
/// an anonymous bookmark for it at startup (FILEMANAGER_UI_FTP_BOOKMARK, honoured
/// only under FILEMANAGER_UI_ISOLATED); the MCP server is started through its
/// Plugins-menu command (via <see cref="McpUiTestBase"/>); and the tests drive the
/// ftp_* and ftp: fs_* tools over MCP-over-HTTP. This exercises the entire UI-less
/// path: MCP transport -> engine tool -> handle-based bridge -> v3 ABI -> the
/// operation engine's connect / login / CWD / LIST / RETR / DELE pipeline -> back
/// across the ABI. No credentials ever cross the boundary (anonymous), matching
/// the security contract.
///
/// Categorised UI (like McpServerUiTests), NOT LiveFtp: the LiveFtp category is
/// reserved for the external, credentialed FTPS server lane (MojeRzeczyFtpsUiTests),
/// which CI excludes because it needs secrets and outbound connectivity. These
/// cases are fully self-contained (in-process 127.0.0.1 loopback, anonymous,
/// deterministic), so they belong in the ordinary UI suite the main gate runs,
/// giving the MCP FTP path real CI coverage. Leaving them in LiveFtp also made
/// NUnit record the sole [Explicit] external test as NotExecuted under the category
/// filter (a non-explicit sibling in the same category suppresses the explicit
/// test), which the harness flags as an unexpected ignore.
/// </summary>
[TestFixture]
[NonParallelizable]
[Category("UI")]
public sealed class LiveFtpMcpUiTests : McpUiTestBase
{
    private const string BookmarkName = "MCP Loopback FTP";
    private const int DirectoryAttr = 0x10; // FILE_ATTRIBUTE_DIRECTORY, as the bridge sets for a dir entry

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

    [Test]
    public async Task Fs_copy_downloads_a_loopback_file_to_a_confined_disk_target()
    {
        // The headline cross-kind capability (mcp-spec.md C.4.3 / T3.3): an ftp:
        // source to a disk target is a download. The remote payload is distinct and
        // non-trivial so the delivered bytes can be compared exactly. The disk
        // target is a WRITE and so must lie within the MCP root allowlist, so this
        // also proves the local side still honours confinement on a cross-kind copy.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        var remotePayload = Enumerable.Range(0, 4096).Select(index => (byte)(index % 251)).ToArray();
        File.WriteAllBytes(Path.Combine(contentRoot, "payload.bin"), remotePayload);

        await using var server = new LoopbackFtpServer(contentRoot);

        // The download writes to a disk target, which must lie within the MCP root
        // allowlist. Seed the workspace root as an allowed root deterministically via
        // the isolated-mode env seam (FILEMANAGER_UI_MCP_ROOTS), set before the plug-in
        // loads, rather than driving the Configuration dialog's folder picker (whose
        // native path edit is unreliable after a mid-test restart).
        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
            ["FILEMANAGER_UI_MCP_ROOTS"] = Workspace.RootDirectory,
        });

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            // Gate on the seeded bookmark so the host:port in the ftp: URL resolves.
            WaitForLoopbackBookmarkHandle(client, server.Port);
            string source = $"ftp://127.0.0.1:{server.Port}/payload.bin";
            string target = Workspace.TargetPath("payload.bin");

            var copied = client.CallTool("fs_copy", new { source, target }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK),
                        $"fs_copy(ftp->disk) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(copied), Is.False,
                        $"fs_copy(ftp->disk) reported an error: {ToolCode(copied)} ({RawText(copied)}). " +
                        $"Server received: [{string.Join(" | ", server.Commands)}]. {client.DescribeLastExchange()}");

            Assert.That(File.Exists(target), Is.True, "The download did not produce the local target file.");
            Assert.That(File.ReadAllBytes(target), Is.EqualTo(remotePayload), "The downloaded bytes differ from the remote file.");

            // structuredContent.bytesCopied is read back from the landed file (the
            // ABI Download reports no count), so it must equal the payload size.
            Assert.That(copied.TryGetProperty("structuredContent", out var structured), Is.True,
                        "The copy result carried no structuredContent.");
            long reported = structured.TryGetProperty("bytesCopied", out var bytes) && bytes.ValueKind == JsonValueKind.Number
                ? bytes.GetInt64() : -1;
            Assert.That(reported, Is.EqualTo(remotePayload.Length),
                        $"bytesCopied did not equal the payload size. Result: {RawText(copied)}.");

            // The server actually received a RETR (the driver drove the engine).
            Assert.That(server.Commands.Any(c => c.StartsWith("RETR", StringComparison.Ordinal)), Is.True,
                        $"The loopback server never received a RETR command. Received: [{string.Join(" | ", server.Commands)}].");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_copy_uploads_a_disk_file_to_the_loopback_over_an_ftp_url()
    {
        // The reverse cross-kind transfer (mcp-spec.md C.4.3 / T3.3): a disk source
        // to an ftp: target is an upload. The source is a confined disk file (a
        // READ, so it must also lie within the allowlist); the remote starts empty
        // and must gain the file with the exact bytes, and the server must receive
        // STOR, proving the driver drove the engine's upload pipeline.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);

        await using var server = new LoopbackFtpServer(contentRoot);

        // The upload READS the local source, which (the empty allowlist is
        // fail-closed) must be within an allowed root. Seed the workspace root via
        // the isolated-mode env seam before the plug-in loads (see the download
        // test for why the dialog folder picker is avoided here).
        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
            ["FILEMANAGER_UI_MCP_ROOTS"] = Workspace.RootDirectory,
        });

        var uploadPayload = Enumerable.Range(0, 4096).Select(index => (byte)((index * 7) % 251)).ToArray();
        var source = Workspace.SourcePath("uploadme.bin");
        File.WriteAllBytes(source, uploadPayload);

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string target = $"ftp://127.0.0.1:{server.Port}/uploaded.bin";

            var copied = client.CallTool("fs_copy", new { source, target }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK),
                        $"fs_copy(disk->ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(copied), Is.False,
                        $"fs_copy(disk->ftp) reported an error: {ToolCode(copied)} ({RawText(copied)}). " +
                        $"Server received: [{string.Join(" | ", server.Commands)}]. {client.DescribeLastExchange()}");

            var landedPath = Path.Combine(contentRoot, "uploaded.bin");
            Assert.That(File.Exists(landedPath), Is.True,
                        $"The upload did not produce the remote file. Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(File.ReadAllBytes(landedPath), Is.EqualTo(uploadPayload), "The uploaded bytes differ from the source.");

            Assert.That(copied.TryGetProperty("structuredContent", out var structured), Is.True,
                        "The copy result carried no structuredContent.");
            long reported = structured.TryGetProperty("bytesCopied", out var bytes) && bytes.ValueKind == JsonValueKind.Number
                ? bytes.GetInt64() : -1;
            Assert.That(reported, Is.EqualTo(uploadPayload.Length),
                        $"bytesCopied did not equal the source size. Result: {RawText(copied)}.");

            Assert.That(server.Commands.Any(c => c.StartsWith("STOR", StringComparison.Ordinal)), Is.True,
                        $"The loopback server never received a STOR command. Received: [{string.Join(" | ", server.Commands)}].");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_stat_describes_a_loopback_file_a_directory_and_a_missing_path_over_ftp()
    {
        // fs_stat on an ftp: path is derived from the parent listing (no ABI Stat):
        // a known file reports its size and no directory bit, a subdirectory reports
        // the directory bit, and a missing name reports exists:false (T3.3).
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        File.WriteAllBytes(Path.Combine(contentRoot, "readme.txt"), ReadmeBytes);
        Directory.CreateDirectory(Path.Combine(contentRoot, "logs"));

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

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string root = $"ftp://127.0.0.1:{server.Port}/";

            var file = client.CallTool("fs_stat", new { path = root + "readme.txt" }, out var fileStatus);
            Assert.That(fileStatus, Is.EqualTo(HttpStatusCode.OK), $"fs_stat(file) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(file), Is.False, $"fs_stat(file) reported an error: {ToolCode(file)} ({RawText(file)}).");
            Assert.That(StructuredBool(file, "exists"), Is.True, "fs_stat(file) did not report the file as existing.");
            Assert.That(StructuredString(file, "kind"), Is.EqualTo("ftp"), "fs_stat(file) kind was not ftp.");
            Assert.That(StructuredLong(file, "size"), Is.EqualTo(ReadmeBytes.Length), "fs_stat(file) size did not match.");
            Assert.That(StructuredLong(file, "attrs") & DirectoryAttr, Is.EqualTo(0), "fs_stat(file) flagged the file as a directory.");

            var dir = client.CallTool("fs_stat", new { path = root + "logs" }, out _);
            Assert.That(IsError(dir), Is.False, $"fs_stat(dir) reported an error: {ToolCode(dir)} ({RawText(dir)}).");
            Assert.That(StructuredBool(dir, "exists"), Is.True, "fs_stat(dir) did not report the directory as existing.");
            Assert.That(StructuredLong(dir, "attrs") & DirectoryAttr, Is.Not.EqualTo(0), "fs_stat(dir) did not set the directory bit.");

            var missing = client.CallTool("fs_stat", new { path = root + "does-not-exist.txt" }, out _);
            Assert.That(IsError(missing), Is.False, $"fs_stat(missing) reported an error: {ToolCode(missing)} ({RawText(missing)}).");
            Assert.That(StructuredBool(missing, "exists"), Is.False, "fs_stat(missing) did not report the path as absent.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_move_from_ftp_to_disk_downloads_then_removes_the_remote_source()
    {
        // A cross-kind fs_move with an ftp: source and a disk target downloads then
        // deletes the remote source (copy + delete), leaving only the local target.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        var payload = Enumerable.Range(0, 2048).Select(index => (byte)((index * 3) % 251)).ToArray();
        var remoteBacking = Path.Combine(contentRoot, "movable.bin");
        File.WriteAllBytes(remoteBacking, payload);

        await using var server = new LoopbackFtpServer(contentRoot);

        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
            ["FILEMANAGER_UI_MCP_ROOTS"] = Workspace.RootDirectory,
        });

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string source = $"ftp://127.0.0.1:{server.Port}/movable.bin";
            string target = Workspace.TargetPath("movable.bin");

            var moved = client.CallTool("fs_move", new { source, target }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), $"fs_move(ftp->disk) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(moved), Is.False,
                        $"fs_move(ftp->disk) reported an error: {ToolCode(moved)} ({RawText(moved)}). Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(StructuredFlag(moved, "moved"), Is.True, "fs_move(ftp->disk) did not report moved:true.");

            Assert.That(File.Exists(target), Is.True, "The move did not produce the local target.");
            Assert.That(File.ReadAllBytes(target), Is.EqualTo(payload), "The moved bytes differ from the remote source.");
            Assert.That(File.Exists(remoteBacking), Is.False, "The move did not remove the remote source.");
            Assert.That(server.Commands.Any(c => c.StartsWith("RETR", StringComparison.Ordinal)), Is.True, "No RETR was received.");
            Assert.That(server.Commands.Any(c => c.StartsWith("DELE", StringComparison.Ordinal)), Is.True, "No DELE was received for the remote source.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_move_from_disk_to_ftp_uploads_then_removes_the_local_source()
    {
        // The reverse cross-kind fs_move uploads then deletes the local source.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);

        await using var server = new LoopbackFtpServer(contentRoot);

        RestartFileManager(new Dictionary<string, string>
        {
            ["FILEMANAGER_UI_FTP_BOOKMARK"] = $"127.0.0.1:{server.Port}",
            ["FILEMANAGER_UI_MCP_ROOTS"] = Workspace.RootDirectory,
        });

        var payload = Enumerable.Range(0, 2048).Select(index => (byte)((index * 5) % 251)).ToArray();
        var source = Workspace.SourcePath("moveme.bin");
        File.WriteAllBytes(source, payload);

        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string target = $"ftp://127.0.0.1:{server.Port}/moved.bin";

            var moved = client.CallTool("fs_move", new { source, target }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), $"fs_move(disk->ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(moved), Is.False,
                        $"fs_move(disk->ftp) reported an error: {ToolCode(moved)} ({RawText(moved)}). Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(StructuredFlag(moved, "moved"), Is.True, "fs_move(disk->ftp) did not report moved:true.");

            var landedPath = Path.Combine(contentRoot, "moved.bin");
            Assert.That(File.Exists(landedPath), Is.True, "The move did not produce the remote file.");
            Assert.That(File.ReadAllBytes(landedPath), Is.EqualTo(payload), "The moved bytes differ from the local source.");
            Assert.That(File.Exists(source), Is.False, "The move did not remove the local source.");
            Assert.That(server.Commands.Any(c => c.StartsWith("STOR", StringComparison.Ordinal)), Is.True, "No STOR was received.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_mkdir_creates_a_directory_on_the_loopback_over_an_ftp_url()
    {
        // fs_mkdir on an ftp: path creates a remote directory (T3.3). The headless
        // driver has no standalone MKD queue item, so it drives an upload-explore of
        // an empty staging dir; the worker CWDs to the parent and issues MKD. The
        // server must receive MKD, the backing directory must appear, and the result
        // must report created:true.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);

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

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string target = $"ftp://127.0.0.1:{server.Port}/newdir";

            var made = client.CallTool("fs_mkdir", new { path = target }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), $"fs_mkdir(ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(made), Is.False,
                        $"fs_mkdir(ftp) reported an error: {ToolCode(made)} ({RawText(made)}). Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(StructuredFlag(made, "created"), Is.True, "fs_mkdir(ftp) did not report created:true.");

            Assert.That(Directory.Exists(Path.Combine(contentRoot, "newdir")), Is.True,
                        $"The remote mkdir did not create the backing directory. Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(server.Commands.Any(c => c.StartsWith("MKD", StringComparison.Ordinal)), Is.True,
                        $"The loopback server never received an MKD command. Received: [{string.Join(" | ", server.Commands)}].");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_copy_ftp_to_ftp_stages_through_a_temp_file_on_the_same_bookmark()
    {
        // ftp -> ftp has no server-side (FXP) transfer, so the engine stages through
        // a bounded host temp file: download the source, upload the scratch copy to
        // the target, remove the scratch (T3.3). A same-bookmark copy exercises the
        // whole path; the source must survive (copy, not move) and the target must
        // gain the exact bytes, with the server seeing both RETR and STOR.
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        var payload = Enumerable.Range(0, 3072).Select(index => (byte)((index * 11) % 251)).ToArray();
        var sourceBacking = Path.Combine(contentRoot, "src.bin");
        File.WriteAllBytes(sourceBacking, payload);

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

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string baseUrl = $"ftp://127.0.0.1:{server.Port}/";

            var copied = client.CallTool("fs_copy", new { source = baseUrl + "src.bin", target = baseUrl + "dst.bin" }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), $"fs_copy(ftp->ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(copied), Is.False,
                        $"fs_copy(ftp->ftp) reported an error: {ToolCode(copied)} ({RawText(copied)}). Server received: [{string.Join(" | ", server.Commands)}].");

            var landed = Path.Combine(contentRoot, "dst.bin");
            Assert.That(File.Exists(landed), Is.True, "The ftp->ftp copy did not produce the target.");
            Assert.That(File.ReadAllBytes(landed), Is.EqualTo(payload), "The relayed bytes differ from the source.");
            Assert.That(File.Exists(sourceBacking), Is.True, "A copy must leave the remote source in place.");
            Assert.That(StructuredLong(copied, "bytesCopied"), Is.EqualTo(payload.Length), "bytesCopied did not equal the staged size.");

            Assert.That(server.Commands.Any(c => c.StartsWith("RETR", StringComparison.Ordinal)), Is.True, "No RETR (download leg) was received.");
            Assert.That(server.Commands.Any(c => c.StartsWith("STOR", StringComparison.Ordinal)), Is.True, "No STOR (upload leg) was received.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Fs_move_ftp_to_ftp_relocates_within_the_bookmark_and_removes_the_source()
    {
        // A same-bookmark ftp -> ftp fs_move stages like the copy, then removes the
        // remote source (copy + delete): the target gains the bytes and the source
        // is gone, with the server seeing RETR, STOR and DELE (T3.3).
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        var payload = Enumerable.Range(0, 2560).Select(index => (byte)((index * 13) % 251)).ToArray();
        var sourceBacking = Path.Combine(contentRoot, "movesrc.bin");
        File.WriteAllBytes(sourceBacking, payload);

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

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string baseUrl = $"ftp://127.0.0.1:{server.Port}/";

            var moved = client.CallTool("fs_move", new { source = baseUrl + "movesrc.bin", target = baseUrl + "movedst.bin" }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), $"fs_move(ftp->ftp) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(moved), Is.False,
                        $"fs_move(ftp->ftp) reported an error: {ToolCode(moved)} ({RawText(moved)}). Server received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(StructuredFlag(moved, "moved"), Is.True, "fs_move(ftp->ftp) did not report moved:true.");

            var landed = Path.Combine(contentRoot, "movedst.bin");
            Assert.That(File.Exists(landed), Is.True, "The ftp->ftp move did not produce the target.");
            Assert.That(File.ReadAllBytes(landed), Is.EqualTo(payload), "The relayed bytes differ from the source.");
            Assert.That(File.Exists(sourceBacking), Is.False, "The move did not remove the remote source.");

            Assert.That(server.Commands.Any(c => c.StartsWith("RETR", StringComparison.Ordinal)), Is.True, "No RETR (download leg) was received.");
            Assert.That(server.Commands.Any(c => c.StartsWith("STOR", StringComparison.Ordinal)), Is.True, "No STOR (upload leg) was received.");
            Assert.That(server.Commands.Any(c => c.StartsWith("DELE", StringComparison.Ordinal)), Is.True, "No DELE (source removal) was received.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    [Test]
    public async Task Ftps_url_to_a_plaintext_bookmark_is_refused_without_connecting()
    {
        // Security guard (C3): the seeded loopback bookmark is PLAIN FTP (anonymous,
        // no TLS). An ftps:// URL that matches it by host:port must be REFUSED with
        // "tlsRequired" rather than silently downgraded -- and because the refusal is
        // a resolver-level policy decision, it happens before any FTP connection, so
        // the stored credential is never put on the wire (mcp-spec.md D-05).
        var contentRoot = Path.Combine(UiTestSettings.TestDataRoot, "live-ftp-mcp", Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(contentRoot);
        File.WriteAllBytes(Path.Combine(contentRoot, "readme.txt"), ReadmeBytes); // a file a non-refused list would return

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

            WaitForLoopbackBookmarkHandle(client, server.Port);
            string secureRoot = $"ftps://127.0.0.1:{server.Port}/";

            var listed = client.CallTool("fs_list", new { path = secureRoot }, out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK),
                        $"fs_list(ftps) was not answered. {client.DescribeLastExchange()}");
            Assert.That(IsError(listed), Is.True,
                        $"fs_list(ftps) to a plaintext bookmark should have been refused, but succeeded: {RawText(listed)}.");
            Assert.That(ToolCode(listed), Is.EqualTo("tlsRequired"),
                        $"fs_list(ftps) was refused with the wrong code: {ToolCode(listed)} ({RawText(listed)}).");

            // The refusal precedes any FTP connection: the loopback server must have
            // seen no LIST and no connection at all, proving the credential was never
            // transmitted by a silent downgrade.
            Assert.That(server.Commands.Any(c => c.StartsWith("LIST", StringComparison.Ordinal)), Is.False,
                        $"A refused ftps request must not reach the server. Received: [{string.Join(" | ", server.Commands)}].");
            Assert.That(server.ConnectionCount, Is.EqualTo(0),
                        "The refused ftps request must not have opened an FTP connection.");
        }
        finally
        {
            StopServer();
            TryDelete(contentRoot);
        }
    }

    // ------------------------------------------------------------ MCP result helpers

    private static bool StructuredBool(JsonElement result, string name) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("structuredContent", out var s) &&
        s.TryGetProperty(name, out var v) && (v.ValueKind == JsonValueKind.True || v.ValueKind == JsonValueKind.False) &&
        v.GetBoolean();

    private static long StructuredLong(JsonElement result, string name) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("structuredContent", out var s) &&
        s.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Number
            ? v.GetInt64() : -1;

    private static string StructuredString(JsonElement result, string name) =>
        result.ValueKind == JsonValueKind.Object &&
        result.TryGetProperty("structuredContent", out var s) &&
        s.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.String
            ? v.GetString() ?? string.Empty : string.Empty;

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

    private static void TryDelete(string directory)
    {
        try { Directory.Delete(directory, recursive: true); } catch { /* best effort under the sandbox root */ }
    }
}
