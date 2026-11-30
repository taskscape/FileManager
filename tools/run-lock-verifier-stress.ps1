[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $ExecutablePath,
    [Parameter(Mandatory = $true)]
    [string] $TestProject,
    [string] $AppVerifierPath,
    # An explicit path supports pre-provisioned SDKs outside the default installation directory.
    [string] $GFlagsPath,
    [Parameter(Mandatory = $true)]
    [string] $LogOutputDirectory,
    [ValidateSet('Baseline', 'Locks', 'Full')]
    [string] $VerifierProfile = 'Locks',
    # Individual layers are run before the full profile so a startup failure identifies the first incompatible verifier provider.
    [ValidateSet('Locks', 'Handles', 'Heaps', 'Exceptions')]
    [string[]] $VerifierLayers,
    [string] $TestFilter = 'TestCategory=LockStress'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'application-verifier-support.ps1')

if (-not (Test-Path -LiteralPath $ExecutablePath)) {
    throw "FileManager executable was not found: $ExecutablePath"
}
if (-not (Test-Path -LiteralPath $TestProject)) {
    throw "FileManager UI test project was not found: $TestProject"
}
if ($VerifierProfile -ne 'Baseline') {
    # Check tools and permissions before entering the mutation/cleanup boundary on a non-administrative runner.
    $AppVerifierPath = Resolve-VerifierTool -Name 'appverif.exe' -ExplicitPath $AppVerifierPath
    Assert-VerifierConfigurationAccess
}

$targetName = Split-Path -Leaf $ExecutablePath

function Invoke-ApplicationVerifier {
    param(
        [Parameter(Mandatory = $true)]
        [string[]] $Arguments
    )

    # appverif.exe is a GUI-subsystem program, so direct PowerShell invocation does not wait for or populate $LASTEXITCODE.
    $process = Start-Process -FilePath $AppVerifierPath -ArgumentList $Arguments -Wait -PassThru -WindowStyle Hidden
    if ($null -eq $process) {
        throw 'Application Verifier did not return a process handle.'
    }

    return $process.ExitCode
}

$resolvedGFlagsPath = $null
if ($VerifierProfile -eq 'Full') {
    # Full PageHeap is deliberately opt-in because it is process-persistent and expensive.
    $resolvedGFlagsPath = Resolve-VerifierTool -Name 'gflags.exe' -ExplicitPath $GFlagsPath
}

# Keep stale TRX files from satisfying a later failed or empty test invocation on a reused self-hosted workspace.
$testResultsDirectory = Join-Path $LogOutputDirectory 'nunit-results'
$trxPath = Join-Path $testResultsDirectory 'verifier-tests.trx'
New-Item -ItemType Directory -Path $testResultsDirectory -Force | Out-Null
if (Test-Path -LiteralPath $trxPath) {
    Remove-Item -LiteralPath $trxPath -Force -ErrorAction Stop
}
$previousExecutable = $env:FILEMANAGER_UI_EXE
$env:FILEMANAGER_UI_EXE = (Resolve-Path -LiteralPath $ExecutablePath).Path
try {
    # Verifier configuration is process-persistent, so every enabled layer is removed in finally.
    # The unary comma keeps a single layer as an array; without it, @('Locks')
    # unrolls to a scalar string and @layers splats as the character 'L'.
    $layers = if ($PSBoundParameters.ContainsKey('VerifierLayers')) { @($VerifierLayers) } elseif ($VerifierProfile -eq 'Full') { @('Heaps', 'Handles', 'Locks', 'Exceptions') } else { , @('Locks') }
    if ($VerifierProfile -ne 'Baseline') {
        $appVerifierExitCode = Invoke-ApplicationVerifier -Arguments (@('-enable') + $layers + @('-for', $targetName))
        if ($appVerifierExitCode -ne 0) {
            throw "Application Verifier failed to enable $($layers -join ', ') for $targetName (exit code $appVerifierExitCode)."
        }
    }

    if ($null -ne $resolvedGFlagsPath) {
        & $resolvedGFlagsPath /p /enable $targetName /full
        if ($LASTEXITCODE -ne 0) {
            throw "gflags failed to enable full PageHeap for $targetName (exit code $LASTEXITCODE)."
        }
    }

    # Preserve the probe result beside verifier XML so CI diagnosis does not depend on an ephemeral console log.
    dotnet test $TestProject --filter $TestFilter --results-directory $testResultsDirectory `
        --logger 'trx;LogFileName=verifier-tests.trx' --logger 'console;verbosity=normal' -- NUnit.NumberOfTestWorkers=0
    if ($LASTEXITCODE -ne 0) {
        throw "The Application Verifier lock stress suite failed (exit code $LASTEXITCODE)."
    }
    Assert-VerifierTestResults -TrxPath $trxPath
}
finally {
    $env:FILEMANAGER_UI_EXE = $previousExecutable
    if ($null -ne $resolvedGFlagsPath) {
        & $resolvedGFlagsPath /p /disable $targetName
        if ($LASTEXITCODE -ne 0) {
            Write-Warning "gflags PageHeap settings could not be removed for $targetName (exit code $LASTEXITCODE)."
        }
    }

    if ($VerifierProfile -ne 'Baseline') {
        $appVerifierExitCode = Invoke-ApplicationVerifier -Arguments @('-delete', 'settings', '-for', $targetName)
        if ($appVerifierExitCode -ne 0) {
            Write-Warning "Application Verifier settings could not be removed for $targetName (exit code $appVerifierExitCode)."
        }
    }

    $verifierLogDirectory = Join-Path $env:USERPROFILE 'AppVerifierLogs'
    if (Test-Path -LiteralPath $verifierLogDirectory) {
        # Copy per-user verifier output into the workspace so the nightly artifact is independent of the runner account name.
        $verifierLogs = @(Get-ChildItem -LiteralPath $verifierLogDirectory -Force)
        if ($verifierLogs.Count -ne 0) {
            New-Item -ItemType Directory -Path $LogOutputDirectory -Force | Out-Null
            Copy-Item -Path (Join-Path $verifierLogDirectory '*') -Destination $LogOutputDirectory -Recurse -Force
        }
    }
}
