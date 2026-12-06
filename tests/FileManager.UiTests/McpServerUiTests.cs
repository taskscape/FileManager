using System.Net;
using System.Net.Sockets;
using System.Text.Json;
using FileManager.UiTests.Infrastructure;
using NUnit.Framework;

namespace FileManager.UiTests;

/// <summary>
/// MCP Server end-to-end scenarios through the running application (mcp-spec.md
/// C.10.3 / T7.3). Each test launches a fresh FileManager, drives the plug-in's
/// Plugins-menu commands (Start / Stop / Configuration) via <see cref="McpUiTestBase"/>
/// exactly as a user would, and then speaks the real MCP-over-HTTP protocol to the
/// loopback endpoint the running server minted. The server is off by default and
/// binds 127.0.0.1 only, so these prove the live wiring: the menu lifecycle, the
/// bearer-token gate, the advertised tool catalogue, loopback-only exposure, and a
/// disk fs_copy that is confined to the configured allowlist (refused without a
/// root, performed with one). The FTP scenarios live in LiveFtpMcpUiTests.
/// </summary>
[TestFixture]
[Category("UI")]
public sealed class McpServerUiTests : McpUiTestBase
{
    private const string SourceFileName = "report.bin";
    private static readonly byte[] Payload = Enumerable.Range(0, 256).Select(value => (byte)value).ToArray();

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

    // ---------------------------------------------------------------- port probes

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
}
