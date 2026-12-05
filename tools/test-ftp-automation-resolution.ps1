[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64',
    # Optional: reuse an already-built ftp.spl of the matching architecture
    # instead of building one. By default the probe builds its own, so it stays
    # self-contained and independently runnable (like the other tools probes).
    [string]$FtpSplPath
)

# FTP automation interface resolution probe (mcp-spec.md task T0.4 / C.4.1).
#
# Builds the real ftp.spl, compiles mcpsrv's real resolver source together with
# tools/ftp_automation_resolution_probe.cpp, and runs the probe against that
# ftp.spl. The probe proves the T0.4 acceptance: a first-party caller resolves
# GetFTPAutomationInterface via GetModuleHandle/GetProcAddress and reads the
# version; the resolution is order-independent; a newer-than-supported request
# degrades gracefully; and the absence of ftp.spl is a clean "FTP unavailable"
# state, never a crash. Kept in parity with scripts/runtests.ps1 and the PR
# build workflow (AGENTS.md testing-parity rule).

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$ftpProject = Join-Path $repositoryRoot 'src\plugins\ftp\vcxproj\ftp.vcxproj'
$resolverSource = Join-Path $repositoryRoot 'src\plugins\mcpsrv\bridge\ftp_automation_resolver.cpp'
$probeSource = Join-Path $PSScriptRoot 'ftp_automation_resolution_probe.cpp'
$mcpsrvIncludeDir = Join-Path $repositoryRoot 'src\plugins\mcpsrv'
$pluginsIncludeDir = Join-Path $repositoryRoot 'src\plugins'
$platform = if ($Architecture -eq 'x86') { 'Win32' } else { 'x64' }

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

# Keep disposable outputs under the gitignored TestResults tree (never the
# system temp, which would trip MSBuild's MSB8029 intermediate-directory check).
$workDirectory = Join-Path $repositoryRoot ('TestResults\ftpauto-spike-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $workDirectory -Force | Out-Null

try {
    $cleanPreamble = Get-VisualStudioCleanEnvironmentPreamble

    # 1) Produce the real ftp.spl (with its lang_ftp dependency) for this architecture.
    $resolvedFtpSpl = $FtpSplPath
    if ([string]::IsNullOrWhiteSpace($resolvedFtpSpl)) {
        $buildDir = (Join-Path $workDirectory 'ftpbuild').TrimEnd('\') + '\'
        New-Item -ItemType Directory -Path $buildDir -Force | Out-Null
        # Hand OPENSAL_BUILD_DIR through a quoted `set` assignment (the output
        # redirect root, trailing backslash required by the project's OutDir
        # concatenation) rather than an unquoted /p:. A TestResults path under a
        # checkout whose name contains spaces would otherwise split into several
        # MSBuild arguments and fail the build before compilation. Mirrors
        # scripts/runtests.ps1 Build-ReleaseGateDebugArtifacts for parity.
        $buildCommand = $cleanPreamble +
            ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64' +
            ' && set "OPENSAL_BUILD_DIR=' + $buildDir + '"' +
            ' && msbuild "' + $ftpProject + '" /t:Build /p:Configuration=Debug /p:Platform=' + $platform +
            ' /p:PlatformToolset=v145 /m:1 /nr:false /v:m'
        & $env:ComSpec /d /s /c $buildCommand
        if ($LASTEXITCODE -ne 0) {
            throw "Building ftp.spl ($platform) for the resolution probe failed with exit code $LASTEXITCODE."
        }
        $built = Get-ChildItem -LiteralPath $buildDir -Filter 'ftp.spl' -File -Recurse | Select-Object -First 1
        if ($null -eq $built) {
            throw "The ftp.spl build did not produce ftp.spl below $buildDir."
        }
        $resolvedFtpSpl = $built.FullName
    }
    elseif (-not (Test-Path -LiteralPath $resolvedFtpSpl -PathType Leaf)) {
        throw "The requested ftp.spl does not exist: $resolvedFtpSpl"
    }

    # 2) Compile mcpsrv's real resolver source together with the probe. The
    #    resolver is host-independent (only <windows.h> + the FTP automation
    #    contract header), so the probe exercises the exact code that ships in
    #    mcpsrv.spl. /WX keeps the probe to the repository's warning-clean bar.
    $probeExecutable = Join-Path $workDirectory 'ftp_automation_resolution_probe.exe'
    $compileCommand = $cleanPreamble +
        ' && call "' + $vsDevCmd + '" -arch=' + $Architecture + ' -host_arch=x64' +
        ' && cd /d "' + $workDirectory + '"' +
        ' && cl /nologo /std:c++latest /EHsc /W4 /WX /utf-8 /DWIN32 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS' +
        ' /I"' + $mcpsrvIncludeDir + '" /I"' + $pluginsIncludeDir + '"' +
        ' /Fe"' + $probeExecutable + '" "' + $probeSource + '" "' + $resolverSource + '"'
    & $env:ComSpec /d /s /c $compileCommand
    if ($LASTEXITCODE -ne 0) {
        throw "Compiling the FTP automation resolution probe failed with exit code $LASTEXITCODE."
    }

    # 3) Run the probe against the real ftp.spl; its exit code is the verdict.
    & $probeExecutable $resolvedFtpSpl
    if ($LASTEXITCODE -ne 0) {
        throw "The FTP automation resolution probe failed with exit code $LASTEXITCODE."
    }
}
finally {
    if (Test-Path -LiteralPath $workDirectory) {
        # The GUID-named directory belongs only to this probe run.
        Remove-Item -LiteralPath $workDirectory -Recurse -Force -ErrorAction SilentlyContinue
    }
}
