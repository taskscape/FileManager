using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;

namespace FileManager.UiTests.Infrastructure;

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
internal sealed class McpLoopbackClient : IDisposable
{
    private readonly int port;
    private readonly string host;
    private readonly string? bearer;
    private string? sessionId;
    private int nextId = 100; // tools/call ids; initialize/list use fixed low ids

    // Diagnostics for the most recent Post: the exact request head and declared
    // body length sent, plus the raw response bytes received. Populated on every
    // call so a failing assertion can show the actual wire exchange (a transport
    // 400 is otherwise opaque from the parsed result element alone).
    public string LastRequestHead { get; private set; } = string.Empty;
    public int LastRequestBodyBytes { get; private set; }
    public string LastRawResponse { get; private set; } = string.Empty;

    public string DescribeLastExchange() =>
        $"REQUEST-HEAD<<{LastRequestHead.Replace("\r\n", "\\r\\n")}>> bodyBytes={LastRequestBodyBytes}; " +
        $"RAW-RESPONSE<<{LastRawResponse.Replace("\r\n", "\\r\\n")}>>";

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
                             "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{}," +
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

    /// <summary>Calls a tool with the given argument object and returns the MCP
    /// tool result element (the JSON-RPC "result": structuredContent, content,
    /// code, isError). Returns an undefined element when the response carries no
    /// result (e.g. a transport-level JSON-RPC error), so callers can assert on
    /// the HTTP status and the element shape.</summary>
    public JsonElement CallTool(string name, object arguments, out HttpStatusCode status)
    {
        int id = nextId++;
        var argumentsJson = JsonSerializer.Serialize(arguments);
        var frame = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"method\":\"tools/call\"," +
                    "\"params\":{\"name\":\"" + name + "\",\"arguments\":" + argumentsJson + "}}";
        var (code, _, body) = Post(frame);
        status = code;
        if (string.IsNullOrEmpty(body))
            return default;
        using var document = JsonDocument.Parse(body);
        return document.RootElement.TryGetProperty("result", out var result)
            ? result.Clone() // clone so it outlives the JsonDocument
            : default;
    }

    /// <summary>Calls fs_copy and returns the stable tool-result code ("" on a
    /// non-error result, e.g. a successful copy).</summary>
    public string CopyFile(string source, string target, out HttpStatusCode status)
    {
        var result = CallTool("fs_copy", new { source, target }, out status);
        return result.ValueKind == JsonValueKind.Object &&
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

        LastRequestHead = head.ToString();
        LastRequestBodyBytes = bodyBytes.Length;

        var request = new List<byte>(Encoding.ASCII.GetBytes(head.ToString()));
        request.AddRange(bodyBytes);

        using var client = new TcpClient();
        client.Connect(IPAddress.Loopback, port);
        client.ReceiveTimeout = 30_000;
        client.SendTimeout = 30_000;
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
        LastRawResponse = text;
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
