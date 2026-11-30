# Shared by the nightly workflow entry point and individual verifier probes so local diagnostics use identical prerequisites.
function Resolve-VerifierTool {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [string]$ExplicitPath,
        [string]$DebuggerDirectory = (Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Windows Kits\10\Debuggers\x64')
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (-not (Test-Path -LiteralPath $ExplicitPath -PathType Leaf)) {
            throw "$Name was not found at the configured path: $ExplicitPath"
        }
        return (Resolve-Path -LiteralPath $ExplicitPath).Path
    }

    # Debugging Tools is normally absent from PATH; choose the SDK's x64 binary for this x64 diagnostic lane.
    $sdkTool = Join-Path $DebuggerDirectory $Name
    if (Test-Path -LiteralPath $sdkTool -PathType Leaf) {
        return $sdkTool
    }
    $command = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -ne $command) {
        return $command.Source
    }
    throw "$Name is required. Pre-provision Debugging Tools for Windows (x64), or supply its explicit path; test jobs do not install system tools."
}

function Assert-VerifierConfigurationAccess {
    # Both tools modify machine-wide image settings. Refuse ordinary runner tokens before attempting any privileged configuration.
    $principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Application Verifier and PageHeap require an elevated diagnostic runner. This ordinary runner cannot configure them; no verifier settings were changed. Provision the diagnostic host outside this workflow.'
    }
}

function Assert-VerifierTestResults {
    param([Parameter(Mandatory = $true)][string]$TrxPath)

    # VSTest returns success for an ignored startup probe or an empty filter; neither proves the application started.
    [xml]$trx = Get-Content -LiteralPath $TrxPath -Raw
    $results = @($trx.SelectNodes("//*[local-name()='UnitTestResult']"))
    $passedResults = @($results | Where-Object { $_.outcome -eq 'Passed' })
    if ($results.Count -eq 0 -or $passedResults.Count -eq 0) {
        throw "Verifier tests did not execute any passing tests. Inspect $TrxPath for missing sandbox prerequisites or an empty filter."
    }
    foreach ($result in $results | Where-Object { $_.outcome -ne 'Passed' }) {
        $messageNode = $result.SelectSingleNode("./*[local-name()='Output']/*[local-name()='ErrorInfo']/*[local-name()='Message']")
        $message = if ($null -eq $messageNode) { '' } else { $messageNode.InnerText }
        # Match runtests' explicitly optional UI capabilities; quarantines are excluded by the nightly filter, never silently ignored.
        $allowedSkip = $result.outcome -eq 'NotExecuted' -and @(
            'Second-volume UI tests skipped: ',
            'Second-volume ADS-unsupported UI tests skipped: ',
            'Install and enable the Zip plug-in, then set FILEMANAGER_UI_ZIP_PLUGIN=1 ',
            'Deploy salamand.chm and set FILEMANAGER_UI_HELP_SEARCH_TERM plus FILEMANAGER_UI_HELP_EXPECTED_RESULT ',
            'Deploy help/<language>/salamand.chm beside the tested executable to run Help Search characterization.'
        ).Where({ $message.StartsWith($_, [StringComparison]::Ordinal) }).Count -ne 0
        if (-not $allowedSkip) {
            throw "Verifier test '$($result.testName)' did not pass ($($result.outcome)): $message"
        }
        Write-Warning "Optional verifier UI test skipped: $($result.testName) - $message"
    }
}
