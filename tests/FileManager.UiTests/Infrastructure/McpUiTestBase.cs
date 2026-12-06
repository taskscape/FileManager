using System.Text.RegularExpressions;
using NUnit.Framework;

namespace FileManager.UiTests.Infrastructure;

/// <summary>
/// Shared MCP-plug-in lifecycle for the end-to-end UI fixtures (McpServerUiTests,
/// LiveFtpMcpUiTests). Every such test launches a real FileManager and drives the
/// plug-in's Plugins-menu commands (Start / Stop / Configuration) exactly as a
/// user would, then speaks the real MCP-over-HTTP protocol to the loopback
/// endpoint the running server minted. This base owns that menu choreography and
/// the allowlist configuration so each fixture carries only the protocol scenario
/// it exercises; it was extracted to remove the byte-identical copies the two
/// fixtures had grown (DRY), and adds no behaviour of its own.
/// </summary>
public abstract class McpUiTestBase : FileOperationUiTestBase
{
    // Plug-in menu commands (src/plugins/mcpsrv/mcpsrv.h): load-order-independent
    // plug-in command ids that WaitForPluginCommand maps to this instance's
    // dynamic Salamander command via the published map.
    private const int CmdStart = 1;      // CMD_START
    private const int CmdStop = 2;       // CMD_STOP
    private const int CmdConfig = 5;     // CMD_CONFIG

    // Configuration dialog controls (src/plugins/mcpsrv/mcpsrv.rh2).
    private const int IdcRoots = 8204;   // IDC_MCP_ROOTS (listbox; marks the dialog)
    private const int IdcRootAdd = 8205; // IDC_MCP_ROOT_ADD

    private const int IdOk = 1;          // standard WinLib OK button
    private const string PluginDll = "mcpsrv.spl";

    // The endpoint is always loopback; only the port is dynamic (listener.cpp).
    // Protected so a fixture can parse the port out of the endpoint it returns.
    protected static readonly Regex EndpointPattern = new(@"http://127\.0\.0\.1:(\d{1,5})", RegexOptions.Compiled);
    // The session token is a 64-char lower-case hex string (security.h MCP_TOKEN_HEX_LEN).
    private static readonly Regex TokenPattern = new(@"\b[0-9a-f]{64}\b", RegexOptions.Compiled);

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
                    $"MCP UI tests require the plug-in beside the executable under test. Missing: {string.Join(", ", missingFiles)}");
    }

    private void InvokeMcp(int pluginCommand, string commandName)
    {
        RequireMcpPluginRuntime();
        NativeCommands.Execute(NativeMainWindowHandle, WaitForPluginCommand(PluginDll, pluginCommand, commandName));
    }

    /// <summary>Starts the server via the menu and reads the loopback endpoint and
    /// session token from the confirmation message box, which it then dismisses.</summary>
    protected (string Endpoint, string Token) StartServer()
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
    protected void StopServer()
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
    protected void AddAllowlistRoot(string root)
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

    protected static void WaitFor(Func<bool> condition, string failure, int timeoutMilliseconds = 30_000)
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
}
