using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using FileManager.UiTests.Infrastructure;
using NUnit.Framework;

namespace FileManager.UiTests;

/// <summary>
/// MCP Server end-to-end scenarios through the running application (mcp-spec.md
/// C.10.3 / T7.3). Each test launches a fresh FileManager, drives the plug-in's
/// Plugins-menu commands (Start / Stop / Configuration) exactly as a user would,
/// and then speaks the real MCP-over-HTTP protocol to the loopback endpoint the
/// running server minted. The server is off by default and binds 127.0.0.1 only,
/// so these prove the live wiring: the menu lifecycle, the bearer-token gate, the
/// advertised tool catalogue, loopback-only exposure, and a disk fs_copy that is
/// confined to the configured allowlist (refused without a root, performed with
/// one). The FTP download case is deferred with the FTP automation phase (T7.2).
/// </summary>
[TestFixture]
[Category("UI")]
public sealed class McpServerUiTests : FileOperationUiTestBase
{
    // Plug-in menu commands (src/plugins/mcpsrv/mcpsrv.h). These are the
    // load-order-independent plug-in command ids; WaitForPluginCommand resolves
    // each to this instance's dynamic Salamander command via the published map.
    private const int CmdStart = 1;      // CMD_START
    private const int CmdStop = 2;       // CMD_STOP
    private const int CmdConfig = 5;     // CMD_CONFIG

    // Configuration dialog controls (src/plugins/mcpsrv/mcpsrv.rh2).
    private const int IdcRoots = 8204;      // IDC_MCP_ROOTS (listbox; marks the dialog)
    private const int IdcRootAdd = 8205;    // IDC_MCP_ROOT_ADD

    // Standard WinLib dialog buttons.
    private const int IdOk = 1;

    private const string PluginDll = "mcpsrv.spl";
    private const string SourceFileName = "report.bin";
    private static readonly byte[] Payload = Enumerable.Range(0, 256).Select(value => (byte)value).ToArray();

    // The endpoint is always loopback; only the port is dynamic (listener.cpp).
    private static readonly Regex EndpointPattern = new(@"http://127\.0\.0\.1:(\d{1,5})", RegexOptions.Compiled);
    // The session token is a 64-char lower-case hex string (security.h MCP_TOKEN_HEX_LEN).
    private static readonly Regex TokenPattern = new(@"\b[0-9a-f]{64}\b", RegexOptions.Compiled);

    protected override void SeedWorkspaceBeforeFileManagerStart(FileOperationWorkspace workspace)
    {
        // A real byte payload under the source folder so a successful copy can be
        // verified against the original, and its absence proves a refused copy.
        File.WriteAllBytes(workspace.SourcePath(SourceFileName), Payload);
    }

    [Test]
    public void Start_reports_a_loopback_endpoint_and_token_then_stop_releases_the_port()
    {
        var (endpoint, token) = StartServer();
        Assert.That(endpoint, Does.StartWith("http://127.0.0.1:"), "Start did not report a loopback endpoint.");
        Assert.That(token, Has.Length.EqualTo(64), "Start did not surface a 64-char session token.");

        // The freshly started server answers an authenticated initialize.
        using (var client = new McpLoopbackClient(endpoint, token))
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "The running server did not accept initialize.");

        StopServer();

        // After Stop the listen socket is closed; a connection is refused (polled
        // because the accept worker tears down a moment after the menu returns).
        WaitFor(() => !IsPortAccepting(ParsePort(endpoint)), "The listener kept accepting after Stop.", 10_000);
    }

    [Test]
    public void A_request_without_a_valid_token_is_rejected()
    {
        var (endpoint, token) = StartServer();
        try
        {
            using var anonymous = new McpLoopbackClient(endpoint, bearerToken: null);
            var noToken = anonymous.Initialize(out var noTokenBody);
            Assert.That(noToken, Is.EqualTo(HttpStatusCode.Unauthorized), "A call without a token was not rejected.");
            Assert.That(JsonRpcErrorCode(noTokenBody), Is.EqualTo(-32001),
                        "The unauthenticated rejection did not carry the MCP auth error code.");

            using var wrongToken = new McpLoopbackClient(endpoint, new string('0', 64));
            Assert.That(wrongToken.Initialize(out _), Is.EqualTo(HttpStatusCode.Unauthorized),
                        "An invalid token was accepted.");

            // The correct token still works, proving the gate rejected the token, not the request shape.
            using var authed = new McpLoopbackClient(endpoint, token);
            Assert.That(authed.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "The valid token was rejected.");
        }
        finally
        {
            StopServer();
        }
    }

    [Test]
    public void An_authenticated_session_lists_the_tool_catalogue()
    {
        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            Assert.That(client.Initialize(out _), Is.EqualTo(HttpStatusCode.OK), "initialize failed.");
            client.NotifyInitialized();

            var tools = client.ListToolNames(out var status);
            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), "tools/list failed.");
            Assert.That(tools, Does.Contain("fs_copy"), "The catalogue did not advertise fs_copy.");
            Assert.That(tools, Does.Contain("fs_list"), "The catalogue did not advertise fs_list.");
            Assert.That(tools, Does.Contain("ftp_list_bookmarks"), "The catalogue did not advertise the FTP tools.");
        }
        finally
        {
            StopServer();
        }
    }

    [Test]
    public void The_listener_binds_loopback_only()
    {
        var (endpoint, token) = StartServer();
        try
        {
            int port = ParsePort(endpoint);
            Assert.That(endpoint, Does.StartWith("http://127.0.0.1:"), "The endpoint host was not loopback.");
            Assert.That(IsPortAccepting(port), Is.True, "The loopback endpoint was not accepting while running.");

            // A non-loopback local address on the same port must NOT accept: the
            // listener bound 127.0.0.1 only (mcp-spec.md C.6.1 / C.12). Skip the
            // negative probe only when this host exposes no routable IPv4.
            foreach (var address in NonLoopbackIPv4Addresses())
                Assert.That(IsPortAccepting(port, address), Is.False,
                            $"The listener accepted a connection on the non-loopback address {address}.");
        }
        finally
        {
            StopServer();
        }
    }

    [Test]
    public void A_disk_copy_outside_the_allowlist_is_refused()
    {
        // Default configuration has an empty allowlist, which is fail-closed
        // (mcp-spec.md C.6.3): an authenticated copy of a real file is refused
        // before the operation runs, and no target is produced.
        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            client.Initialize(out _);
            client.NotifyInitialized();

            var source = Workspace.SourcePath(SourceFileName);
            var target = Workspace.TargetPath("copied.bin");
            var toolCode = client.CopyFile(source, target, out var status);

            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), "The copy request was not answered.");
            Assert.That(toolCode, Is.EqualTo("accessDenied"), "An out-of-allowlist copy was not refused.");
            Assert.That(File.Exists(target), Is.False, "A refused copy still produced a target file.");
        }
        finally
        {
            StopServer();
        }
    }

    [Test]
    public void A_disk_copy_within_an_allowed_root_completes_end_to_end()
    {
        // Configure the workspace root (which contains both the -l source and -r
        // target folders) as an allowed root, then start: the copy now passes
        // confinement and the real Win32 backend performs it (mcp-spec.md C.6.3/T2.1).
        AddAllowlistRoot(Workspace.RootDirectory);
        var (endpoint, token) = StartServer();
        try
        {
            using var client = new McpLoopbackClient(endpoint, token);
            client.Initialize(out _);
            client.NotifyInitialized();

            var source = Workspace.SourcePath(SourceFileName);
            var target = Workspace.TargetPath("copied.bin");
            var toolCode = client.CopyFile(source, target, out var status);

            Assert.That(status, Is.EqualTo(HttpStatusCode.OK), "The copy request was not answered.");
            Assert.That(toolCode, Is.Empty, $"A copy within the allowlist failed with tool code '{toolCode}'.");
            Assert.That(File.Exists(target), Is.True, "The copy did not produce the target file.");
            Assert.That(File.ReadAllBytes(target), Is.EqualTo(Payload), "The copied bytes differ from the source.");
            Assert.That(File.ReadAllBytes(source), Is.EqualTo(Payload), "The source was not left intact by the copy.");
        }
        finally
        {
            StopServer();
        }
    }

    // ---------------------------------------------------------------- menu flows

    private static void RequireMcpPluginRuntime()
    {
        // MCP Server is built with the solution and staged beside the executable,
        // so a missing plug-in is a packaging defect, not an optional capability.
        var runtimeRoot = Path.GetDirectoryName(UiTestSettings.ExecutablePath) ?? string.Empty;
        var requiredFiles = new[]
        {
            Path.Combine(runtimeRoot, "plugins", "mcpsrv", "mcpsrv.spl"),
            Path.Combine(runtimeRoot, "plugins", "mcpsrv", "lang", "english.slg"),
        };
        var missingFiles = requiredFiles.Where(path => !File.Exists(path)).ToArray();
        Assert.That(missingFiles, Is.Empty,
                    $"MCP Server UI tests require the plug-in beside the executable under test. Missing: {string.Join(", ", missingFiles)}");
    }

    private void InvokeMcp(int pluginCommand, string commandName)
    {
        RequireMcpPluginRuntime();
        NativeCommands.Execute(NativeMainWindowHandle, WaitForPluginCommand(PluginDll, pluginCommand, commandName));
    }

    /// <summary>Starts the server via the menu and reads the loopback endpoint and
    /// session token from the confirmation message box, which it then dismisses.</summary>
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

    /// <summary>Stops the server via the menu and dismisses the confirmation box.</summary>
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

    /// <summary>Adds an allowed root through the Configuration dialog and its folder
    /// picker, the only user path to the allowlist, then persists with OK. Must run
    /// before Start, since the allowlist is read when the listener binds.</summary>
    private void AddAllowlistRoot(string root)
    {
        InvokeMcp(CmdConfig, "Configuration");
        var config = WaitForTopLevel(handle => NativeCommands.HasDialogControl(handle, IdcRoots), 30_000,
                                     "The MCP configuration dialog did not open.");
        NativeCommands.PostDialogButtonClick(config, IdcRootAdd);

        // The "Add allowed root" folder picker is the Windows common IFileOpenDialog
        // (shellib.cpp): type the path into its folder edit and confirm.
        var picker = WaitForTopLevel(handle => NativeCommands.GetWindowTitle(handle)
                                         .Contains("Add allowed root", StringComparison.Ordinal),
                                     30_000, "The allowed-root folder picker did not open.");
        TypePathAndConfirmFolderPicker(picker, root);

        // The chosen root is now a listbox entry; persist the dialog.
        WaitFor(() => NativeCommands.GetTopLevelWindows(Application.ProcessId).All(handle => handle != picker),
                "The folder picker did not close after confirming the root.");
        NativeCommands.PostDialogButtonClick(config, IdOk);
        WaitFor(() => NativeCommands.GetTopLevelWindows(Application.ProcessId).All(handle => handle != config),
                "The configuration dialog did not close after OK.");
    }

    private void TypePathAndConfirmFolderPicker(nint picker, string path)
    {
        // The common item dialog's file-name edit is a DirectUI child whose UIA
        // ValuePattern.SetValue hangs cross-process on this Windows build (a UIA
        // timeout), so set the path natively with WM_SETTEXT and confirm through the
        // dialog's stable IDOK button rather than its OS-localized "Select Folder"
        // caption. Typing a full existing folder path and confirming selects it in
        // pick-folders mode.
        NativeCommands.SetFolderPickerPath(picker, path);
        NativeCommands.PostDialogButtonClick(picker, IdOk);
    }

    // ---------------------------------------------------------------- native helpers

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
            return false; // a window may be torn down mid-scan; try the next
        }
    }

    private static void WaitFor(Func<bool> condition, string failure, int timeoutMilliseconds = 30_000)
    {
        var deadline = DateTime.UtcNow + TimeSpan.FromMilliseconds(timeoutMilliseconds);
        while (DateTime.UtcNow < deadline)
        {
            try
            {
                if (condition())
                    return;
            }
            catch (Exception ex) when (ex is System.Runtime.InteropServices.COMException or FlaUI.Core.Exceptions.ElementNotAvailableException)
            {
                // A dialog can be rebuilt between UIA reads; poll again.
            }
            Thread.Sleep(200);
        }
        Assert.Fail(failure);
    }

    private static int ParsePort(string endpoint) => int.Parse(EndpointPattern.Match(endpoint).Groups[1].Value);

    private static IEnumerable<IPAddress> NonLoopbackIPv4Addresses()
    {
        IPAddress[] addresses;
        try { addresses = Dns.GetHostAddresses(Dns.GetHostName()); }
        catch (SocketException) { yield break; }
        foreach (var address in addresses)
            if (address.AddressFamily == AddressFamily.InterNetwork && !IPAddress.IsLoopback(address))
                yield return address;
    }

    private static bool IsPortAccepting(int port, IPAddress? address = null)
    {
        using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
        try
        {
            var result = socket.BeginConnect(address ?? IPAddress.Loopback, port, null, null);
            // A refused port returns fast; cap the wait so a dropped (firewalled)
            // non-loopback probe is treated as "not accepting" rather than hanging.
            if (!result.AsyncWaitHandle.WaitOne(TimeSpan.FromSeconds(2)))
                return false;
            socket.EndConnect(result);
            return true;
        }
        catch (SocketException)
        {
            return false;
        }
    }

    private static int JsonRpcErrorCode(string body)
    {
        if (string.IsNullOrEmpty(body))
            return 0;
        using var document = JsonDocument.Parse(body);
        return document.RootElement.TryGetProperty("error", out var error) && error.TryGetProperty("code", out var code)
            ? code.GetInt32()
            : 0;
    }

    // ---------------------------------------------------------------- MCP client

    /// <summary>A minimal MCP-over-HTTP client for the loopback endpoint that speaks
    /// the exact wire contract the shipped stdio proxy uses (mcpsrv-stdio.exe and
    /// tools/mcp_http_socket_probe.cpp): one JSON-RPC request per raw TCP connection,
    /// with only Host / Authorization / [Mcp-Session-Id] / Content-Type /
    /// Content-Length headers, after which the server answers and closes
    /// (Connection: close, http_server.cpp). A general-purpose HttpClient is
    /// deliberately avoided: it layers HTTP/1.1 keep-alive and connection-pooling
    /// semantics onto requests that this minimal one-shot endpoint does not
    /// implement. The client adopts the Mcp-Session-Id the server mints on
    /// initialize and echoes it on every later request.</summary>
    private sealed class McpLoopbackClient : IDisposable
    {
        private readonly int port;
        private readonly string host;
        private readonly string? bearer;
        private string? sessionId;

        public McpLoopbackClient(string endpoint, string? bearerToken)
        {
            var uri = new Uri(endpoint);
            host = uri.Host;
            port = uri.Port;
            bearer = bearerToken;
        }

        public HttpStatusCode Initialize(out string body)
        {
            const string frame = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"," +
                                 "\"params\":{\"protocolVersion\":\"2025-11-05\",\"capabilities\":{}," +
                                 "\"clientInfo\":{\"name\":\"ui-test\",\"version\":\"1.0\"}}}";
            var (status, headers, responseBody) = Post(frame);
            if (headers.TryGetValue("mcp-session-id", out var id) && !string.IsNullOrEmpty(id))
                sessionId = id;
            body = responseBody;
            return status;
        }

        public void NotifyInitialized() =>
            Post("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

        public IReadOnlyList<string> ListToolNames(out HttpStatusCode status)
        {
            var (code, _, body) = Post("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
            status = code;
            var names = new List<string>();
            if (!string.IsNullOrEmpty(body))
            {
                using var document = JsonDocument.Parse(body);
                if (document.RootElement.TryGetProperty("result", out var result) &&
                    result.TryGetProperty("tools", out var tools) && tools.ValueKind == JsonValueKind.Array)
                    foreach (var tool in tools.EnumerateArray())
                        if (tool.TryGetProperty("name", out var name))
                            names.Add(name.GetString() ?? string.Empty);
            }
            return names;
        }

        /// <summary>Calls fs_copy and returns the stable tool-result code ("" on a
        /// non-error result, e.g. a successful copy).</summary>
        public string CopyFile(string source, string target, out HttpStatusCode status)
        {
            var arguments = JsonSerializer.Serialize(new { source, target });
            var frame = "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\"," +
                        "\"params\":{\"name\":\"fs_copy\",\"arguments\":" + arguments + "}}";
            var (code, _, body) = Post(frame);
            status = code;
            if (string.IsNullOrEmpty(body))
                return string.Empty;
            using var document = JsonDocument.Parse(body);
            return document.RootElement.TryGetProperty("result", out var result) &&
                   result.TryGetProperty("code", out var codeValue) && codeValue.ValueKind == JsonValueKind.String
                ? codeValue.GetString() ?? string.Empty
                : string.Empty;
        }

        /// <summary>Sends one JSON-RPC frame over a fresh loopback TCP connection with
        /// the server's exact HTTP framing, then reads the whole response (the server
        /// sends Content-Length and closes) and splits it at the header terminator.</summary>
        private (HttpStatusCode Status, Dictionary<string, string> Headers, string Body) Post(string frame)
        {
            var bodyBytes = Encoding.UTF8.GetBytes(frame);
            var head = new StringBuilder();
            head.Append("POST /mcp HTTP/1.1\r\n");
            head.Append("Host: ").Append(host).Append("\r\n");
            if (!string.IsNullOrEmpty(bearer))
                head.Append("Authorization: Bearer ").Append(bearer).Append("\r\n");
            if (!string.IsNullOrEmpty(sessionId))
                head.Append("Mcp-Session-Id: ").Append(sessionId).Append("\r\n");
            head.Append("Content-Type: application/json\r\n");
            head.Append("Content-Length: ").Append(bodyBytes.Length).Append("\r\n\r\n");

            var request = new List<byte>(Encoding.ASCII.GetBytes(head.ToString()));
            request.AddRange(bodyBytes);

            using var client = new TcpClient();
            client.Connect(IPAddress.Loopback, port);
            client.ReceiveTimeout = 15_000;
            client.SendTimeout = 15_000;
            using var stream = client.GetStream();
            stream.Write(request.ToArray(), 0, request.Count);
            stream.Flush();

            // One response per connection: read to EOF (the server closes after the
            // reply), then split the raw bytes at the header terminator.
            using var buffer = new MemoryStream();
            var chunk = new byte[4096];
            try
            {
                int read;
                while ((read = stream.Read(chunk, 0, chunk.Length)) > 0)
                    buffer.Write(chunk, 0, read);
            }
            catch (IOException)
            {
                // A reset after the full reply was already buffered still yields a
                // complete response; a genuinely truncated read is caught below.
            }

            var raw = buffer.ToArray();
            var text = Encoding.UTF8.GetString(raw);
            var terminator = text.IndexOf("\r\n\r\n", StringComparison.Ordinal);
            if (terminator < 0)
                throw new IOException($"The server returned a malformed HTTP response ({raw.Length} bytes).");

            var headText = text.Substring(0, terminator);
            var responseBody = text.Substring(terminator + 4);
            var lines = headText.Split("\r\n");

            var headers = new Dictionary<string, string>(StringComparer.Ordinal);
            for (int i = 1; i < lines.Length; i++)
            {
                var colon = lines[i].IndexOf(':');
                if (colon <= 0)
                    continue;
                var name = lines[i].Substring(0, colon).Trim().ToLowerInvariant();
                headers[name] = lines[i].Substring(colon + 1).Trim();
            }
            return ((HttpStatusCode)ParseStatusCode(lines[0]), headers, responseBody);
        }

        // "HTTP/1.1 200 OK" -> 200; a missing/garbled status line yields 0 so the
        // caller's status assertion fails loudly rather than reading a stale value.
        private static int ParseStatusCode(string statusLine)
        {
            var parts = statusLine.Split(' ', 3);
            return parts.Length >= 2 && int.TryParse(parts[1], out var code) ? code : 0;
        }

        public void Dispose() { }
    }
}
