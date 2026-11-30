[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'application-verifier-support.ps1')

# Exercise discovery and actual TRX outcomes without changing machine-wide verifier settings or launching the UI.
$testRoot = Join-Path ([IO.Path]::GetTempPath()) ('FileManager-verifier-contract-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $testRoot | Out-Null
$checks = 0
function Assert-Rejected {
    param([scriptblock]$Action, [string]$ExpectedMessage)
    try { & $Action }
    catch {
        if ($_.Exception.Message -notlike "*$ExpectedMessage*") { throw }
        return
    }
    throw "Expected rejection containing '$ExpectedMessage'."
}
function Write-ProbeResults {
    param([string]$Results)
    $path = Join-Path $testRoot 'results.trx'
    [IO.File]::WriteAllText($path, '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010"><Results>' + $Results + '</Results></TestRun>')
    return $path
}
try {
    $toolName = 'filemanager-test-gflags-' + [Guid]::NewGuid().ToString('N') + '.exe'
    $sdkTool = Join-Path $testRoot $toolName
    [IO.File]::WriteAllText($sdkTool, '')
    if ((Resolve-VerifierTool -Name $toolName -DebuggerDirectory $testRoot) -ne $sdkTool) {
        throw 'SDK discovery must find tools absent from PATH.'
    }
    $checks++
    if ((Resolve-VerifierTool -Name $toolName -ExplicitPath $sdkTool -DebuggerDirectory 'missing-sdk') -ne $sdkTool) {
        throw 'Explicit tool locations must support nonstandard pre-provisioned SDK installations.'
    }
    $checks++
    Assert-Rejected { Resolve-VerifierTool -Name $toolName -ExplicitPath (Join-Path $testRoot 'missing.exe') } 'configured path'
    $checks++
    Remove-Item -LiteralPath $sdkTool
    Assert-Rejected { Resolve-VerifierTool -Name $toolName -DebuggerDirectory $testRoot } 'Pre-provision'
    $checks++

    $passed = '<UnitTestResult testName="startup" outcome="Passed" />'
    $missingSandbox = '<UnitTestResult testName="startup" outcome="NotExecuted"><Output><ErrorInfo><Message>Set FILEMANAGER_UI_TESTDATA_ROOT to an absolute filemanager-testdata directory before running UI tests.</Message></ErrorInfo></Output></UnitTestResult>'
    Assert-VerifierTestResults -TrxPath (Write-ProbeResults $passed)
    $checks++
    Assert-Rejected { Assert-VerifierTestResults -TrxPath (Write-ProbeResults '') } 'did not execute'
    $checks++
    Assert-Rejected { Assert-VerifierTestResults -TrxPath (Write-ProbeResults $missingSandbox) } 'did not execute'
    $checks++
    Assert-Rejected { Assert-VerifierTestResults -TrxPath (Write-ProbeResults ($passed + $missingSandbox)) } 'FILEMANAGER_UI_TESTDATA_ROOT'
    $checks++
    Assert-Rejected { Assert-VerifierTestResults -TrxPath (Write-ProbeResults ($passed + '<UnitTestResult testName="failure" outcome="Failed" />')) } 'did not pass'
    $checks++
    $optional = '<UnitTestResult testName="second-volume" outcome="NotExecuted"><Output><ErrorInfo><Message>Second-volume UI tests skipped: fixed writable D:\ is unavailable.</Message></ErrorInfo></Output></UnitTestResult>'
    Assert-VerifierTestResults -TrxPath (Write-ProbeResults ($passed + $optional))
    $checks++
    Write-Host "Application Verifier runner regression checks passed: $checks."
}
finally {
    # The temporary GUID directory is created by this test and contains only synthetic tools and results.
    Remove-Item -LiteralPath $testRoot -Recurse -Force
}
