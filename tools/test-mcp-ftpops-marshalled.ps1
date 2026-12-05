[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64'
)

# MCP main-thread marshalling IFtpOps test (mcp-spec.md task T4.2 / C.4). Builds
# mcpsrv's real decorator (src/plugins/mcpsrv/bridge/ftpops_marshalled.cpp) and the
# probe, using ONLY the mcpsrv and engine include roots -- no plug-in, host, or SDK
# libraries -- then runs the probe, which drives CMarshalledFtpOps against a fake
# inner IFtpOps and an injected runner (forwarding, exactly-once hop, and the
# ftpUnavailable fallback when the hop fails). Like the engine probe, the decorator
# is compiled twice per architecture: once with default char signedness and once
# with /J (char unsigned, the way mcpsrv.spl actually builds), so any accidental
# dependence on char signedness fails here rather than only inside the plug-in.
# Kept in parity with scripts/runtests.ps1 and the PR build workflow (AGENTS.md).

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$mcpsrvDir = Join-Path $repositoryRoot 'src\plugins\mcpsrv'
$engineDir = Join-Path $mcpsrvDir 'engine'
$bridgeDir = Join-Path $mcpsrvDir 'bridge'
$probeSource = Join-Path $PSScriptRoot 'mcp_ftpops_marshalled_probe.cpp'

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

$temporaryDirectory = Join-Path ([System.IO.Path]::GetTempPath()) ('OpenSalamander-mcp-ftpmarshal-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporaryDirectory | Out-Null

try {
    # The real decorator only; the inner IFtpOps and the runner are doubles in the
    # probe. No SDK, no ftp.spl, no host.
    $sourceFiles = @(
        (Join-Path $bridgeDir 'ftpops_marshalled.cpp')
    ) | ForEach-Object { '"' + $_ + '"' }

    # The second pass adds /J (char unsigned) to match the plug-in build.
    $passes = @(
        @{ Name = 'default-char-signedness'; Flags = '' },
        @{ Name = 'unsigned-char (/J, plug-in parity)'; Flags = ' /J' }
    )

    foreach ($pass in $passes) {
        $probeExecutable = Join-Path $temporaryDirectory ('mcp_ftpops_marshalled_probe_' + $Architecture + '_' + ([Guid]::NewGuid().ToString('N')) + '.exe')
        $compilerCommand = (
            (Get-VisualStudioCleanEnvironmentPreamble) + ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64 && cd /d "' + $temporaryDirectory + '" && ' +
            # Only the mcpsrv / engine include roots: no plug-in, host, or SDK libraries.
            'cl /nologo /std:c++latest /EHsc /W4 /WX /sdl /guard:cf /utf-8 /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_CRT_SECURE_NO_WARNINGS' + $pass.Flags + ' ' +
            '/I"' + $mcpsrvDir + '" /I"' + $engineDir + '" ' +
            '/Fe"' + $probeExecutable + '" "' + $probeSource + '" ' + ($sourceFiles -join ' ')
        )

        Write-Host ("Compiling MCP marshalled-FtpOps probe ($Architecture, " + $pass.Name + ')...')
        & $env:ComSpec /d /c $compilerCommand
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP marshalled-FtpOps probe compilation failed (' + $pass.Name + ") with exit code $LASTEXITCODE.")
        }

        & $probeExecutable
        if ($LASTEXITCODE -ne 0) {
            throw ('MCP marshalled-FtpOps probe failed (' + $pass.Name + ") with exit code $LASTEXITCODE.")
        }
    }
}
finally {
    if (Test-Path -LiteralPath $temporaryDirectory) {
        # The GUID-named directory belongs only to this probe and must not persist between CI runs.
        Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force
    }
}
