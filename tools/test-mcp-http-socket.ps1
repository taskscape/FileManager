[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64'
)

# MCP-over-HTTP loopback-socket test (mcp-spec.md task T4 / C.6.1 transport).
# Builds mcpsrv's real socket channel (src/plugins/mcpsrv/server/socket_channel.cpp)
# together with the real HTTP endpoint, the real Win32 file-ops backend, the real
# FTP-ops bridge + resolver, and the host-independent protocol engine -- then runs
# the probe, which drives the whole stack over a REAL 127.0.0.1 TCP connection
# against a temporary directory. No plug-in host and no ftp.spl: it is the SDK-free
# part of the server the listener will host, exercised end to end on the wire.
# Like the engine probe, the sources are compiled twice per architecture: once
# with default char signedness and once with /J (char unsigned, the way mcpsrv.spl
# actually builds), so any accidental dependence on char signedness fails here
# rather than only inside the plug-in. Kept in parity with scripts/runtests.ps1
# and the PR build workflow (AGENTS.md testing-parity rule).

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$mcpsrvDir = Join-Path $repositoryRoot 'src\plugins\mcpsrv'
$engineDir = Join-Path $mcpsrvDir 'engine'
$serverDir = Join-Path $mcpsrvDir 'server'
$bridgeDir = Join-Path $mcpsrvDir 'bridge'
$srcDirectory = Join-Path $repositoryRoot 'src'
$pluginsIncludeDir = Join-Path $repositoryRoot 'src\plugins'
$probeSource = Join-Path $PSScriptRoot 'mcp_http_socket_probe.cpp'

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

$temporaryDirectory = Join-Path ([System.IO.Path]::GetTempPath()) ('OpenSalamander-mcp-http-socket-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporaryDirectory | Out-Null

try {
    # The real socket channel + HTTP endpoint + disk backend + FTP bridge/resolver,
    # plus the engine translation units they dispatch to. No SDK, no plug-in host,
    # no ftp.spl (the bridge resolves to ftpUnavailable). ws2_32.lib is pulled in by
    # the #pragma comment(lib) in socket_channel.cpp.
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

    # The second pass adds /J (char unsigned) to match the plug-in build.
    $passes = @(
        @{ Name = 'default-char-signedness'; Flags = '' },
        @{ Name = 'unsigned-char (/J, plug-in parity)'; Flags = ' /J' }
    )

    foreach ($pass in $passes) {
        $probeExecutable = Join-Path $temporaryDirectory ('mcp_http_socket_probe_' + $Architecture + '_' + ([Guid]::NewGuid().ToString('N')) + '.exe')
        $compilerCommand = (
            (Get-VisualStudioCleanEnvironmentPreamble) + ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64 && cd /d "' + $temporaryDirectory + '" && ' +
            # mcpsrv / engine / src / plugins include roots: engine + server headers
            # and the FTP plug-in's ftpautomation.h the resolver needs. No SDK/host libs.
            'cl /nologo /std:c++latest /EHsc /W4 /WX /sdl /guard:cf /utf-8 /DWIN32 /D_WINDOWS /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_CRT_SECURE_NO_WARNINGS' + $pass.Flags + ' ' +
            '/I"' + $mcpsrvDir + '" /I"' + $engineDir + '" /I"' + $srcDirectory + '" /I"' + $pluginsIncludeDir + '" ' +
            '/Fe"' + $probeExecutable + '" "' + $probeSource + '" ' + ($sourceFiles -join ' ')
        )

        Write-Host ("Compiling MCP HTTP loopback-socket probe ($Architecture, " + $pass.Name + ')...')
        & $env:ComSpec /d /c $compilerCommand
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP HTTP loopback-socket probe compilation failed (' + $pass.Name + ") with exit code $LASTEXITCODE.")
        }

        & $probeExecutable
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP HTTP loopback-socket probe failed (' + $pass.Name + ") with exit code $LASTEXITCODE.")
        }
    }
}
finally {
    if (Test-Path -LiteralPath $temporaryDirectory) {
        # The GUID-named directory belongs only to this probe and must not persist between CI runs.
        Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force
    }
}
