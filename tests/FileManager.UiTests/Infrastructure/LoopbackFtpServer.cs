using System.Collections.Concurrent;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Text;

namespace FileManager.UiTests.Infrastructure;

// A general, filesystem-backed loopback FTP server for the headless FTP
// automation tests (mcp-spec.md C.4.3 / C.10, the LiveFtp lane). Unlike
// LoopbackFtpDownloadServer -- which serves one scripted payload with pause
// barriers for the panel download-reliability characterization -- this one
// mirrors a real directory tree on disk so the headless driver's list,
// download, upload, delete, mkdir and recursive-delete can run against it and be
// asserted against the actual files. It accepts anonymous login (any USER/PASS),
// speaks enough of RFC 959 + a few extensions (PASV/EPSV/PORT, TYPE I, LIST/
// MLSD/NLST, RETR/STOR with REST, DELE, MKD, RMD, SIZE, MDTM, CWD/CDUP) for the
// FTP plug-in's own worker and listing parser, and binds loopback only.
//
// Every path the client names is resolved under the fixture root and confined to
// it, so a buggy client (or test) can never read or write outside the throwaway
// directory. The server runs entirely in-process on background tasks; dispose it
// (await using) to stop the listener and drain the client tasks.
internal sealed class LoopbackFtpServer : IAsyncDisposable
{
    private readonly TcpListener listener = new(IPAddress.Loopback, 0);
    private readonly CancellationTokenSource cancellation = new();
    private readonly ConcurrentBag<Task> clients = [];
    private readonly Task acceptTask;
    private readonly string root;

    // The command trace (PASS arguments are redacted) lets a test assert which
    // verbs the worker actually issued, e.g. that a recursive delete explored
    // before removing.
    internal readonly ConcurrentQueue<string> Commands = new();

    // Count of accepted control connections. Distinguishes "the worker never
    // connected" (0) from "connected but sent no command" (>0 with empty
    // Commands), which the command trace alone cannot tell apart.
    private int connectionCount;
    internal int ConnectionCount => Volatile.Read(ref connectionCount);

    internal int Port => ((IPEndPoint)listener.LocalEndpoint).Port;

    // 'contentRoot' is the directory the server exposes as "/"; the caller owns
    // its lifetime and seeds whatever fixture tree the test needs.
    internal LoopbackFtpServer(string contentRoot)
    {
        root = Path.GetFullPath(contentRoot);
        Directory.CreateDirectory(root);
        listener.Start();
        acceptTask = AcceptAsync();
    }

    private async Task AcceptAsync()
    {
        try
        {
            while (!cancellation.IsCancellationRequested)
            {
                var accepted = await listener.AcceptTcpClientAsync(cancellation.Token);
                Interlocked.Increment(ref connectionCount);
                clients.Add(ServeAsync(accepted));
            }
        }
        catch (OperationCanceledException) when (cancellation.IsCancellationRequested) { }
        catch (SocketException) when (cancellation.IsCancellationRequested) { }
    }

    private async Task ServeAsync(TcpClient client)
    {
        using (client)
        {
            TcpListener? passive = null;
            IPEndPoint? active = null;
            var stream = client.GetStream();
            using var reader = new StreamReader(stream, Encoding.UTF8, false, leaveOpen: true);
            var token = cancellation.Token;
            string cwd = "/";       // POSIX-style current directory, relative to root
            long restOffset = 0;    // pending REST offset, consumed by the next RETR/STOR
            try
            {
                await Reply("220 FileManager loopback FTP fixture ready");
                while (await reader.ReadLineAsync(token) is { } line)
                {
                    var separator = line.IndexOf(' ');
                    var command = (separator < 0 ? line : line[..separator]).ToUpperInvariant();
                    var argument = separator < 0 ? string.Empty : line[(separator + 1)..];
                    Commands.Enqueue(command == "PASS" ? "PASS <omitted>" : line);
                    switch (command)
                    {
                        case "USER": await Reply("331 Password required"); break;
                        case "PASS": await Reply("230 Logged in"); break;
                        case "SYST": await Reply("215 UNIX Type: L8"); break;
                        case "FEAT":
                            await Reply("211-Features\r\n SIZE\r\n MDTM\r\n MLSD\r\n REST STREAM\r\n UTF8\r\n211 End");
                            break;
                        case "OPTS": await Reply("200 OK"); break;
                        case "TYPE": case "NOOP": case "ALLO": await Reply("200 OK"); break;
                        case "PWD": case "XPWD": await Reply($"257 \"{cwd}\" is current directory"); break;
                        case "CWD":
                        {
                            var target = Combine(cwd, argument);
                            if (target is not null && Directory.Exists(ToLocal(target)))
                            {
                                cwd = target;
                                await Reply("250 Directory changed");
                            }
                            else
                                await Reply("550 No such directory");
                            break;
                        }
                        case "CDUP": case "XCUP":
                            cwd = Parent(cwd);
                            await Reply("250 Directory changed");
                            break;
                        case "PASV": case "EPSV":
                            passive?.Stop();
                            passive = new TcpListener(IPAddress.Loopback, 0);
                            passive.Start();
                            var dataPort = ((IPEndPoint)passive.LocalEndpoint).Port;
                            await Reply(command == "PASV"
                                ? $"227 Entering Passive Mode (127,0,0,1,{dataPort / 256},{dataPort % 256})"
                                : $"229 Entering Extended Passive Mode (|||{dataPort}|)");
                            break;
                        case "PORT":
                        {
                            var parts = argument.Split(',');
                            var address = IPAddress.Parse(string.Join('.', parts.Take(4)));
                            if (parts.Length != 6 || !IPAddress.IsLoopback(address))
                                throw new InvalidDataException("Non-loopback FTP data address.");
                            active = new IPEndPoint(address, int.Parse(parts[4]) * 256 + int.Parse(parts[5]));
                            await Reply("200 PORT accepted");
                            break;
                        }
                        case "REST":
                            restOffset = long.Parse(argument, CultureInfo.InvariantCulture);
                            await Reply("350 Restart accepted");
                            break;
                        case "LIST": case "MLSD": case "NLST":
                        {
                            var localDir = ToLocal(ListTargetDirectory(cwd, command, argument));
                            if (localDir is null || !Directory.Exists(localDir))
                            {
                                await Reply("550 No such directory");
                                break;
                            }
                            await Reply("150 Opening listing data connection");
                            using (var data = await DataConnection())
                            await using (var dataStream = data.GetStream())
                            {
                                var bytes = Encoding.UTF8.GetBytes(BuildListing(localDir, command));
                                await dataStream.WriteAsync(bytes, token);
                            }
                            await Reply("226 Listing complete");
                            break;
                        }
                        case "SIZE":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            await Reply(local is not null && File.Exists(local)
                                ? $"213 {new FileInfo(local).Length}"
                                : "550 No such file");
                            break;
                        }
                        case "MDTM":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            await Reply(local is not null && File.Exists(local)
                                ? $"213 {File.GetLastWriteTimeUtc(local):yyyyMMddHHmmss}"
                                : "550 No such file");
                            break;
                        }
                        case "RETR":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            if (local is null || !File.Exists(local))
                            {
                                await Reply("550 No such file");
                                restOffset = 0;
                                break;
                            }
                            await Reply("150 Opening binary data connection");
                            using (var data = await DataConnection())
                            await using (var dataStream = data.GetStream())
                            await using (var file = new FileStream(local, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                            {
                                if (restOffset > 0 && restOffset <= file.Length)
                                    file.Seek(restOffset, SeekOrigin.Begin);
                                await file.CopyToAsync(dataStream, token);
                            }
                            restOffset = 0;
                            await Reply("226 Transfer complete");
                            break;
                        }
                        case "STOR": case "APPE":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            if (local is null)
                            {
                                await Reply("550 Invalid path");
                                restOffset = 0;
                                break;
                            }
                            await Reply("150 Opening binary data connection");
                            var mode = command == "APPE" ? FileMode.Append
                                     : restOffset > 0 ? FileMode.OpenOrCreate : FileMode.Create;
                            using (var data = await DataConnection())
                            await using (var dataStream = data.GetStream())
                            await using (var file = new FileStream(local, mode, FileAccess.Write, FileShare.None))
                            {
                                if (command == "STOR" && restOffset > 0 && restOffset <= file.Length)
                                    file.Seek(restOffset, SeekOrigin.Begin);
                                await dataStream.CopyToAsync(file, token);
                            }
                            restOffset = 0;
                            await Reply("226 Transfer complete");
                            break;
                        }
                        case "DELE":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            if (local is not null && File.Exists(local))
                            {
                                File.Delete(local);
                                await Reply("250 File deleted");
                            }
                            else
                                await Reply("550 No such file");
                            break;
                        }
                        case "MKD": case "XMKD":
                        {
                            var target = Combine(cwd, argument);
                            var local = ToLocal(target);
                            if (local is null || Directory.Exists(local) || File.Exists(local))
                            {
                                await Reply("550 Cannot create directory");
                                break;
                            }
                            Directory.CreateDirectory(local);
                            await Reply($"257 \"{target}\" created");
                            break;
                        }
                        case "RMD": case "XRMD":
                        {
                            var local = ToLocal(Combine(cwd, argument));
                            if (local is not null && Directory.Exists(local))
                            {
                                Directory.Delete(local, recursive: false);
                                await Reply("250 Directory removed");
                            }
                            else
                                await Reply("550 No such directory");
                            break;
                        }
                        case "ABOR": await Reply("226 Transfer aborted"); break;
                        case "QUIT": await Reply("221 Goodbye"); return;
                        default: await Reply("502 Command not implemented"); break;
                    }
                }
            }
            catch (OperationCanceledException) when (token.IsCancellationRequested) { }
            catch (IOException) when (token.IsCancellationRequested || !client.Connected) { }
            finally { passive?.Stop(); }

            Task Reply(string text) => stream.WriteAsync(Encoding.UTF8.GetBytes(text + "\r\n"), token).AsTask();

            async Task<TcpClient> DataConnection()
            {
                if (passive is not null)
                {
                    var data = await passive.AcceptTcpClientAsync(token);
                    passive.Stop();
                    passive = null;
                    return data;
                }
                if (active is null)
                    throw new InvalidDataException("FTP client did not select a data endpoint.");
                var connection = new TcpClient();
                await connection.ConnectAsync(active.Address, active.Port, token);
                active = null;
                return connection;
            }
        }
    }

    // LIST/MLSD/NLST may carry a path argument; when absent they list the current
    // directory. A leading '-' is an ls option (e.g. "LIST -al"), not a path.
    private static string? ListTargetDirectory(string cwd, string command, string argument)
    {
        argument = argument.Trim();
        if (argument.Length == 0 || argument.StartsWith('-'))
            return cwd;
        return Combine(cwd, argument);
    }

    private string BuildListing(string localDirectory, string command)
    {
        var builder = new StringBuilder();
        var directory = new DirectoryInfo(localDirectory);
        foreach (var entry in directory.GetFileSystemInfos().OrderBy(e => e.Name, StringComparer.Ordinal))
        {
            bool isDir = (entry.Attributes & FileAttributes.Directory) != 0;
            long size = isDir ? 0 : ((FileInfo)entry).Length;
            var modified = entry.LastWriteTimeUtc;
            switch (command)
            {
                case "NLST":
                    builder.Append(entry.Name).Append("\r\n");
                    break;
                case "MLSD":
                    builder.Append(isDir ? "type=dir;" : $"type=file;size={size};")
                           .Append($"modify={modified:yyyyMMddHHmmss}; ")
                           .Append(entry.Name).Append("\r\n");
                    break;
                default: // LIST: a standard Unix "ls -l" line the plug-in parser understands.
                    // Single spaces and the "Mon dd yyyy" date exactly match the
                    // format the shipped server-type parser accepts in the panel
                    // download tests (LoopbackFtpDownloadServer), so the headless
                    // driver's autodetect parses this listing identically.
                    builder.Append(isDir ? "drwxr-xr-x" : "-rw-r--r--")
                           .Append(" 1 fixture fixture ")
                           .Append(size.ToString(CultureInfo.InvariantCulture))
                           .Append(' ')
                           .Append(modified.ToString("MMM dd yyyy", CultureInfo.InvariantCulture))
                           .Append(' ')
                           .Append(entry.Name).Append("\r\n");
                    break;
            }
        }
        return builder.ToString();
    }

    // === Path confinement ===================================================
    //
    // Combine a POSIX current directory with a client argument into a normalized
    // POSIX path rooted at "/", rejecting any traversal above the root. ToLocal
    // then maps it onto the real filesystem under 'root' and re-checks, so no
    // command can touch anything outside the fixture tree.

    private static string? Combine(string cwd, string argument)
    {
        var start = argument.StartsWith('/') ? "/" : cwd;
        var segments = new List<string>(start.Split('/', StringSplitOptions.RemoveEmptyEntries));
        foreach (var raw in argument.Split('/', StringSplitOptions.RemoveEmptyEntries))
        {
            if (raw == ".")
                continue;
            if (raw == "..")
            {
                if (segments.Count == 0)
                    return null; // traversal above the root
                segments.RemoveAt(segments.Count - 1);
            }
            else
                segments.Add(raw);
        }
        return "/" + string.Join('/', segments);
    }

    private static string Parent(string cwd)
    {
        var segments = new List<string>(cwd.Split('/', StringSplitOptions.RemoveEmptyEntries));
        if (segments.Count > 0)
            segments.RemoveAt(segments.Count - 1);
        return "/" + string.Join('/', segments);
    }

    private string? ToLocal(string? posix)
    {
        if (posix is null)
            return null;
        var relative = posix.TrimStart('/').Replace('/', Path.DirectorySeparatorChar);
        var full = Path.GetFullPath(Path.Combine(root, relative));
        // Defence in depth: the normalized local path must stay within the root.
        var rootWithSeparator = root.EndsWith(Path.DirectorySeparatorChar)
            ? root
            : root + Path.DirectorySeparatorChar;
        if (!full.Equals(root, StringComparison.OrdinalIgnoreCase) &&
            !full.StartsWith(rootWithSeparator, StringComparison.OrdinalIgnoreCase))
            return null;
        return full;
    }

    public async ValueTask DisposeAsync()
    {
        cancellation.Cancel();
        listener.Stop();
        try { await acceptTask; } catch (OperationCanceledException) { }
        await Task.WhenAll(clients);
        cancellation.Dispose();
    }
}
