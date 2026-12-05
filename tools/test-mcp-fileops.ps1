[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64'
)

# MCP disk file-ops boundary test (mcp-spec.md T2.1 acceptance): builds the
# plug-in's Win32 IFileOps backend (server\fileops_win.cpp) together with the
# host-independent path engine (engine\path_kind.cpp) using cl.exe with ONLY the
# engine and server include paths and the Windows SDK (kernel32) -- no plug-in,
# host, SDK plug-in, or WinLib libraries -- then runs the probe that exercises
# list/stat/copy/move/delete/mkdir against a real temp file system.
#
# Mirrors test-mcp-engine.ps1: the backend is compiled exactly as mcpsrv.spl
# builds it (PrecompiledHeader=NotUsing, WINVER/_WIN32_WINNT=0x0601) and twice per
# architecture -- default char signedness and /J (char unsigned, the plug-in's
# build) -- so any accidental dependence on char signedness fails here rather
# than only inside the shipped plug-in.

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$engineDirectory = Join-Path $repositoryRoot 'src\plugins\mcpsrv\engine'
$serverDirectory = Join-Path $repositoryRoot 'src\plugins\mcpsrv\server'
$srcDirectory = Join-Path $repositoryRoot 'src'
$probeSource = Join-Path $PSScriptRoot 'mcp_fileops_probe.cpp'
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
    throw 'No Visual Studio developer command environment was found.'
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

$temporaryDirectory = Join-Path ([System.IO.Path]::GetTempPath()) ('OpenSalamander-mcp-fileops-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporaryDirectory | Out-Null

try {
    # The Win32 backend plus the host-independent path engine it reuses for
    # resolved-path confinement. No SDK plug-in, WinLib, or sockets.
    $sourceFiles = @(
        (Join-Path $serverDirectory 'fileops_win.cpp'),
        (Join-Path $engineDirectory 'path_kind.cpp')
    ) | ForEach-Object { '"' + $_ + '"' }

    # The second pass adds /J (char unsigned) to match the plug-in build; the
    # backend must behave identically, so both passes must link and pass.
    $passes = @(
        @{ Name = 'default-char-signedness'; Flags = '' },
        @{ Name = 'unsigned-char (/J, plug-in parity)'; Flags = ' /J' }
    )

    foreach ($pass in $passes) {
        $probeExecutable = Join-Path $temporaryDirectory ('mcp_fileops_probe_' + $Architecture + '_' + ([Guid]::NewGuid().ToString('N')) + '.exe')
        $compilerCommand = (
            (Get-VisualStudioCleanEnvironmentPreamble) + ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64 && cd /d "' + $temporaryDirectory + '" && ' +
            # Parity with mcpsrv.spl: WINVER/_WIN32_WINNT=0x0601, /W4 /WX /sdl /guard:cf.
            'cl /nologo /std:c++latest /EHsc /W4 /WX /sdl /guard:cf /utf-8 /DWINVER=0x0601 /D_WIN32_WINNT=0x0601 /D_CRT_SECURE_NO_WARNINGS' + $pass.Flags + ' ' +
            '/I"' + $engineDirectory + '" /I"' + $serverDirectory + '" /I"' + $srcDirectory + '" ' +
            '/Fe"' + $probeExecutable + '" "' + $probeSource + '" ' + ($sourceFiles -join ' ')
        )

        Write-Host ("Compiling MCP file-ops probe ($Architecture, " + $pass.Name + ')...')
        & $env:ComSpec /d /c $compilerCommand
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP file-ops probe compilation failed (' + $pass.Name + ") with exit code $LASTEXITCODE."
            )
        }

        & $probeExecutable
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP file-ops probe failed (' + $pass.Name + ") with exit code $LASTEXITCODE."
            )
        }
    }
}
finally {
    if (Test-Path -LiteralPath $temporaryDirectory) {
        # The GUID-named directory belongs only to this probe and must not persist between CI runs.
        Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force
    }
}
