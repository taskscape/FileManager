[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64'
)

# MCP stdio-proxy end-to-end test (mcp-spec.md task T5.1 / D-02).
# Builds the REAL stdio proxy executable (src/plugins/mcpsrv-stdio/main.cpp) and a
# probe that stands up the REAL MCP server stack (socket channel + HTTP endpoint +
# Win32 file-ops backend + FTP bridge + protocol engine) on a 127.0.0.1 ephemeral
# port, then has the probe spawn the proxy as a separate process and drive a full
# initialize -> notifications/initialized -> tools/call session through it over the
# proxy's stdin/stdout. It proves a stdio-only MCP client reaches the loopback
# server through the proxy, that the proxy adopts and echoes the Mcp-Session-Id so
# the tool call lands on the initialized session, and that the proxy exits cleanly
# when stdin closes. No plug-in host and no ftp.spl.
#
# Char-signedness parity (the /J dual-pass the engine and HTTP-socket probes run)
# is NOT repeated here: those two probes already compile the identical engine
# translation units both ways, and the novel surface this test adds -- the proxy
# subprocess and its stdio framing -- carries no char-signedness dependence, so a
# third dual-pass would only add CI time. Kept in parity with scripts/runtests.ps1
# and the PR build workflow (AGENTS.md testing-parity rule).

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$mcpsrvDir = Join-Path $repositoryRoot 'src\plugins\mcpsrv'
$engineDir = Join-Path $mcpsrvDir 'engine'
$serverDir = Join-Path $mcpsrvDir 'server'
$bridgeDir = Join-Path $mcpsrvDir 'bridge'
$srcDirectory = Join-Path $repositoryRoot 'src'
$pluginsIncludeDir = Join-Path $repositoryRoot 'src\plugins'
$proxySource = Join-Path $repositoryRoot 'src\plugins\mcpsrv-stdio\main.cpp'
$probeSource = Join-Path $PSScriptRoot 'mcp_stdio_proxy_probe.cpp'

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsDevCmdCandidates = @(
    # Prefer the repository's authoritative VS 2026 environment when it is installed.
    (Join-Path ${env:ProgramW6432} 'Microsoft Visual Studio\18\Insiders\Common7\Tools\VsDevCmd.bat')
)
if (Test-Path -LiteralPath $vswhere) {
    # Restrict discovery to VS 2026 so an older installation cannot supply the test compiler.
    $vsInstall = & $vswhere -latest -products * -version '[18.0,19.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not [string]::IsNullOrWhiteSpace($vsInstall)) {
        $vsDevCmdCandidates += Join-Path $vsInstall.Trim() 'Common7\Tools\VsDevCmd.bat'
    }
}
$vsDevCmd = $vsDevCmdCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if ([string]::IsNullOrWhiteSpace($vsDevCmd)) {
    throw 'No Visual Studio 2026 developer command environment was found.'
}

# Clear a previously imported VS shell inside the probe's cmd.exe so VsDevCmd does not duplicate compiler paths beyond cmd.exe's line limit.
function Get-VisualStudioCleanEnvironmentPreamble {
    $variables = @(
        'INCLUDE', 'EXTERNAL_INCLUDE', 'LIB', 'LIBPATH',
        'VSINSTALLDIR', 'VCINSTALLDIR', 'VCToolsInstallDir', 'VCToolsRedistDir', 'VCToolsVersion',
        'WindowsSdkDir', 'WindowsSDKVersion', 'WindowsSDKLibVersion', 'UniversalCRTSdkDir', 'UCRTVersion',
        'DevEnvDir', 'VisualStudioVersion', 'VS180COMNTOOLS',
        'VSCMD_ARG_TGT_ARCH', 'VSCMD_ARG_HOST_ARCH', 'VSCMD_VER',
        '__VSCMD_PREINIT_PATH', '__VSCMD_PREINIT_INCLUDE', '__VSCMD_PREINIT_LIB',
        '__VSCMD_PREINIT_LIBPATH', '__VSCMD_PREINIT_EXTERNAL_INCLUDE'
    )
    return (($variables | ForEach-Object { 'set "' + $_ + '="' }) -join ' && ')
}

$temporaryDirectory = Join-Path ([System.IO.Path]::GetTempPath()) ('OpenSalamander-mcp-stdio-proxy-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporaryDirectory | Out-Null

try {
    $cleanPreamble = Get-VisualStudioCleanEnvironmentPreamble

    # 1) Build the real proxy executable from its single translation unit. ws2_32.lib
    #    is pulled in by the #pragma comment(lib) in main.cpp. Same strictness bar as
    #    the probes (/W4 /WX /sdl); the shipped vcxproj build is a superset of this.
    $proxyExecutable = Join-Path $temporaryDirectory ('mcpsrv-stdio_' + $Architecture + '.exe')
    $proxyCompileCommand = (
        $cleanPreamble + ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64 && cd /d "' + $temporaryDirectory + '" && ' +
        'cl /nologo /std:c++latest /EHsc /W4 /WX /sdl /guard:cf /DWIN32 /D_WINDOWS /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_CRT_SECURE_NO_WARNINGS ' +
        '/Fe"' + $proxyExecutable + '" "' + $proxySource + '"'
    )
    Write-Host ("Compiling mcpsrv-stdio proxy ($Architecture)...")
    & $env:ComSpec /d /c $proxyCompileCommand
    if ($LASTEXITCODE -ne 0) {
        throw "mcpsrv-stdio proxy compilation failed with exit code $LASTEXITCODE."
    }

    # 2) Build the end-to-end probe together with the SDK-free server + engine TUs
    #    it hosts in-process (the same source set the HTTP-socket probe links).
    $sourceFiles = @(
        (Join-Path $serverDir 'socket_channel.cpp'),
        (Join-Path $serverDir 'http_server.cpp'),
        (Join-Path $serverDir 'fileops_win.cpp'),
        (Join-Path $bridgeDir 'ftpops_bridge.cpp'),
        (Join-Path $bridgeDir 'ftp_automation_resolver.cpp'),
        (Join-Path $engineDir 'jsonrpc.cpp'),
        (Join-Path $engineDir 'mcp_session.cpp'),
        (Join-Path $engineDir 'tools.cpp'),
        (Join-Path $engineDir 'path_kind.cpp'),
        (Join-Path $engineDir 'progress.cpp')
    ) | ForEach-Object { '"' + $_ + '"' }

    $probeExecutable = Join-Path $temporaryDirectory ('mcp_stdio_proxy_probe_' + $Architecture + '.exe')
    $probeCompileCommand = (
        $cleanPreamble + ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64 && cd /d "' + $temporaryDirectory + '" && ' +
        'cl /nologo /std:c++latest /EHsc /W4 /WX /sdl /guard:cf /utf-8 /DWIN32 /D_WINDOWS /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_CRT_SECURE_NO_WARNINGS ' +
        '/I"' + $mcpsrvDir + '" /I"' + $engineDir + '" /I"' + $srcDirectory + '" /I"' + $pluginsIncludeDir + '" ' +
        '/Fe"' + $probeExecutable + '" "' + $probeSource + '" ' + ($sourceFiles -join ' ')
    )
    Write-Host ("Compiling MCP stdio-proxy end-to-end probe ($Architecture)...")
    & $env:ComSpec /d /c $probeCompileCommand
    if ($LASTEXITCODE -ne 0) {
        throw "MCP stdio-proxy probe compilation failed with exit code $LASTEXITCODE."
    }

    # 3) Run the probe; it spawns the proxy (argv[1]) and drives it over stdio.
    & $probeExecutable $proxyExecutable
    if ($LASTEXITCODE -ne 0) {
        throw "MCP stdio-proxy end-to-end probe failed with exit code $LASTEXITCODE."
    }
}
finally {
    if (Test-Path -LiteralPath $temporaryDirectory) {
        # The GUID-named directory belongs only to this probe and must not persist between CI runs.
        Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force
    }
}
