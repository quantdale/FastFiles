<#
    hardening-campaign Phase 8: CI-parity drift contract. Extracts the
    canonical job manifest from the CURRENT .github/workflows/ci.yml and
    requires the local parity orchestrator's embedded manifest + hosted-ref
    citations to match it exactly, so a workflow change can never silently
    leave the local parity definition stale. Also pins the truth-label
    vocabulary: local parity must never phrase itself as hosted CI success.
    Headless text/parse checks only; runs nothing from the workflow.
#>

$ErrorActionPreference = 'Stop'
$failures = 0
function Check {
    param([bool] $Condition, [string] $Description)
    if ($Condition) { Write-Host "PASS: $Description" } else { Write-Host "FAIL: $Description"; $script:failures++ }
}

$repoRoot = Resolve-Path (Join-Path $PSScriptRoot '..\..\..')
$workflowPath = Join-Path $repoRoot '.github\workflows\ci.yml'
$orchestratorPath = Join-Path $repoRoot 'verify\Invoke-CiParity.ps1'
$openSpecPath = Join-Path $repoRoot 'verify\Invoke-OpenSpecStrict.ps1'
$classificationPath = Join-Path $repoRoot 'verify\core\CiParity.psm1'
$composePath = Join-Path $repoRoot 'verify\release\ReleaseReadinessCompose.psm1'
Check (Test-Path -LiteralPath $workflowPath) 'current workflow file exists'
Check (Test-Path -LiteralPath $orchestratorPath) 'local parity orchestrator exists'
Check (Test-Path -LiteralPath $openSpecPath) 'standalone OpenSpec child exists'
Check (Test-Path -LiteralPath $classificationPath) 'CI-parity classification module exists'
Check (Test-Path -LiteralPath $composePath) 'release readiness compose module exists'
if (-not (Test-Path -LiteralPath $workflowPath) -or -not (Test-Path -LiteralPath $orchestratorPath) -or -not (Test-Path -LiteralPath $composePath)) {
    if ($failures -gt 0) { exit 1 } else { exit 0 }
}

$workflow = Get-Content -LiteralPath $workflowPath -Raw
$orchestrator = Get-Content -LiteralPath $orchestratorPath -Raw
$openSpec = Get-Content -LiteralPath $openSpecPath -Raw
$compose = Get-Content -LiteralPath $composePath -Raw

# Canonical extraction: job ids are the indent-2 keys under the top-level
# `jobs:` mapping (two-space indent, no deeper). Not a raw-text hash --
# structural, so comments/reformat do not false-alarm while job adds/drops do.
$jobsMatch = [regex]::Match($workflow, '(?ms)^jobs:\r?\n((?:  [A-Za-z0-9_-]+:.*\r?\n)+)')
Check $jobsMatch.Success 'workflow exposes a jobs mapping'
$workflowJobs = @()
if ($jobsMatch.Success) {
    foreach ($m in [regex]::Matches($jobsMatch.Groups[1].Value, '(?m)^  ([A-Za-z0-9_-]+):')) {
        $workflowJobs += $m.Groups[1].Value
    }
}
$workflowJobs = @($workflowJobs | Sort-Object -Unique)
Check ($workflowJobs.Count -gt 0) 'job ids extracted from current workflow'

# The orchestrator's embedded manifest.
$manifestMatch = [regex]::Match($orchestrator, '\$script:ParityWorkflowJobs = @\(([^)]*)\)')
Check $manifestMatch.Success 'parity orchestrator embeds the canonical job manifest'
$manifestJobs = @()
if ($manifestMatch.Success) {
    foreach ($m in [regex]::Matches($manifestMatch.Groups[1].Value, "'([^']+)'")) {
        $manifestJobs += $m.Groups[1].Value
    }
}
$manifestJobs = @($manifestJobs | Sort-Object -Unique)
$joinedWorkflow = $workflowJobs -join '|'
$joinedManifest = $manifestJobs -join '|'
Check (($joinedWorkflow -eq $joinedManifest)) ("job manifest matches current workflow (workflow=[" + ($workflowJobs -join ',') + "] orchestrator=[" + ($manifestJobs -join ',') + "]")
Check ($orchestrator -match 'ffvolumescanner_terminal_tests' -and $orchestrator -match '14 targets \+ 14 tests') 'local ASan parity includes the expanded 14-target suite from hosted CI'

# Structural ASan target parity, exact --show-only=json-v1 discovery, and
# --no-tests=error enforcement across ci.yml, Invoke-CiParity.ps1, and
# ReleaseReadinessCompose.psm1.
function Get-AsanTargetArray {
    param([string] $Text)
    $m = [regex]::Match($Text, '(?s)\$asanTargets\s*=\s*@\((?<body>[^)]*)\)')
    if (-not $m.Success) { return @() }
    $targets = @()
    foreach ($t in [regex]::Matches($m.Groups['body'].Value, "'([^']+)'")) {
        $targets += $t.Groups[1].Value
    }
    return $targets
}
function Test-HasAsanExactDiscovery {
    param([string] $Text)
    $hasShowOnly = ($Text -match '--show-only=json-v1')
    $hasRegexFromTargets = ($Text -match '\$asanRegex\s*=\s*''\^\(''\s*\+\s*\(\$asanTargets\s*-join\s*''\|''\)\s*\+\s*''\)\$''')
    $hasMissingCheck = ($Text -match '\$missingTests') -and ($Text -match '\$unexpectedTests') -and ($Text -match '\$discoveredTests\.Count\s*-eq\s*0')
    return ($hasShowOnly -and $hasRegexFromTargets -and $hasMissingCheck)
}
function Test-HasAsanBuildFromTargets {
    param([string] $Text)
    return ($Text -match '--build\s+--preset\s+asan\s+--target\s+@asanTargets') -or
           ($Text -match '''--build'',\s*''--preset'',\s*''asan'',\s*''--target''\)\s*\+\s*\$asanTargets')
}
function Test-HasAsanNoTestsError {
    param([string] $Text)
    return ($Text -match '(?m)CTestExe\s+--test-dir\s+build/asan\s+-R\s+\$asanRegex\b[^\r\n]*--no-tests=error') -or
           ($Text -match '(?m)''--test-dir'',\s*\$asanBuildDir,\s*''-R'',\s*\$asanRegex,\s*''--output-on-failure'',\s*''--no-tests=error''')
}

$ciAsanTargets = @(Get-AsanTargetArray -Text $workflow)
$parityAsanTargets = @(Get-AsanTargetArray -Text $orchestrator)
$composeAsanTargets = @(Get-AsanTargetArray -Text $compose)

$ciAsanUnique = @($ciAsanTargets | Sort-Object -Unique)
$parityAsanUnique = @($parityAsanTargets | Sort-Object -Unique)
$composeAsanUnique = @($composeAsanTargets | Sort-Object -Unique)

Check ($ciAsanTargets.Count -gt 0 -and $ciAsanTargets.Count -eq $ciAsanUnique.Count) "ci.yml ASan target list extracted with no duplicates (count=$($ciAsanTargets.Count))"
Check ($parityAsanTargets.Count -gt 0 -and $parityAsanTargets.Count -eq $parityAsanUnique.Count) "Invoke-CiParity.ps1 ASan target list extracted with no duplicates (count=$($parityAsanTargets.Count))"
Check ($composeAsanTargets.Count -gt 0 -and $composeAsanTargets.Count -eq $composeAsanUnique.Count) "ReleaseReadinessCompose.psm1 ASan target list extracted with no duplicates (count=$($composeAsanTargets.Count))"

Check (Test-HasAsanBuildFromTargets -Text $workflow) 'ci.yml ASan build uses $asanTargets directly'
Check (Test-HasAsanBuildFromTargets -Text $orchestrator) 'Invoke-CiParity.ps1 ASan build uses $asanTargets directly'
Check (Test-HasAsanBuildFromTargets -Text $compose) 'ReleaseReadinessCompose.psm1 ASan build uses $asanTargets directly'

$ciParityEqual = ($ciAsanTargets.Count -eq $parityAsanTargets.Count) -and (($ciAsanUnique -join '|') -eq ($parityAsanUnique -join '|'))
$ciComposeEqual = ($ciAsanTargets.Count -eq $composeAsanTargets.Count) -and (($ciAsanUnique -join '|') -eq ($composeAsanUnique -join '|'))
Check ($ciParityEqual -and $ciComposeEqual) ("ASan target sets are identical across ci.yml ($($ciAsanTargets.Count)), Invoke-CiParity.ps1 ($($parityAsanTargets.Count)), and ReleaseReadinessCompose.psm1 ($($composeAsanTargets.Count))")

Check (Test-HasAsanExactDiscovery -Text $workflow) 'ci.yml verifies exact ASan target discovery via --show-only=json-v1 before running tests'
Check (Test-HasAsanExactDiscovery -Text $orchestrator) 'Invoke-CiParity.ps1 verifies exact ASan target discovery via --show-only=json-v1 before running tests'
Check (Test-HasAsanExactDiscovery -Text $compose) 'ReleaseReadinessCompose.psm1 verifies exact ASan target discovery via --show-only=json-v1 before running tests'

Check (Test-HasAsanNoTestsError -Text $workflow) 'ci.yml ASan ctest invocation passes --no-tests=error'
Check (Test-HasAsanNoTestsError -Text $orchestrator) 'Invoke-CiParity.ps1 ASan ctest invocation passes --no-tests=error'
Check (Test-HasAsanNoTestsError -Text $compose) 'ReleaseReadinessCompose.psm1 ASan ctest invocation passes --no-tests=error'
Check ($compose -match "'-R',\s*'\^ffdoc_drift_tests\$',\s*'--output-on-failure',\s*'--no-tests=error'") 'ReleaseReadinessCompose.psm1 ffdoc_drift_tests ctest invocation passes --no-tests=error'

# Every job must be cited by hosted line-range reference in the orchestrator
# (the parity mapping itself, not just the names).
$jobCitations = @{
    'build'                 = 'ci.yml:13-67'
    'asan'                  = 'ci.yml:87-139'
    'hygiene'               = 'ci.yml:141-210'
    'release-qualification' = 'ci.yml:212-253'
}
foreach ($job in $workflowJobs) {
    if ($jobCitations.ContainsKey($job)) {
        Check ($orchestrator -like '*' + $jobCitations[$job] + '*') "orchestrator cites hosted steps for job '$job' ($($jobCitations[$job]))"
    } else {
        Check $false "job '$job' has no registered hosted-ref citation -- extend Invoke-CiParity.ps1 and this test together"
    }
}

# Truth-label vocabulary: local parity can never claim hosted success.
Check ($orchestrator -match 'LOCAL-PARITY-NOT-HOSTED-CI') 'orchestrator labels output as local parity, not hosted CI'
Check ($orchestrator -notmatch 'EXTERNALLY_BLOCKED_BILLING|lastGreenRun|33985962357|HOSTED_CI:') 'local parity contains no fixed or inferred hosted run status'
Check ($orchestrator -match 'workflowJobs\s+=' -and $orchestrator -match 'steps\s*=') 'local report retains workflow mapping and local step results'
Check ($orchestrator -notmatch 'GitHub CI PASS') 'orchestrator never contains a GitHub CI PASS claim'
foreach ($code in @("'PASS'", "'FAIL'", "'SKIPPED'")) {
    Check ($orchestrator -like '*' + $code + '*') "result vocabulary includes $code"
}
Check (($orchestrator -match 'exit 0') -and ($orchestrator -match 'exit 2') -and ($orchestrator -match 'exit 1')) 'exit vocabulary maps to 0/1/2 harness codes'
# residual-defect-closure-and-certification-completion 2.1: deterministic
# OpenSpec resolution + honest three-way classification (PASS / validation
# FAIL / tool-unavailable), exercised through the pure truth table.
Check ($openSpec -match [regex]::Escape('npx --yes --package=@fission-ai/openspec@1.8.0 -- openspec validate --all --strict')) 'OpenSpec child uses the pinned package with the npm-11 -- executable separator'
Check ($workflow -match [regex]::Escape('npx --yes --package=@fission-ai/openspec@1.8.0 -- openspec validate --all --strict')) 'hosted OpenSpec command matches the local pinned invocation'
Check ($openSpec -match 'Get-Command npm' -and $openSpec -match 'Get-Command npx') 'OpenSpec child proves npm/npx resolution before invocation'
Check ($orchestrator -match 'UnavailableExitCode' -and $orchestrator -match 'Get-CiParityOverallStatus') 'required step skips use explicit aggregate classification'
Check ($openSpec -notmatch 'openspec@latest') 'OpenSpec invocation is version-pinned (no latest/uncontrolled resolution)'
Check ($openSpec -notmatch '& npx') 'OpenSpec child avoids the call-operator npx form (Roaming-shim argument mangling on Windows)'

Import-Module $classificationPath -Force -DisableNameChecking
Check ((Get-CiParityStepStatus -ExitCode 0) -eq 'PASS') 'step exit 0 is PASS'
Check ((Get-CiParityStepStatus -ExitCode 1) -eq 'FAIL') 'ordinary validator exit 1 is FAIL'
Check ((Get-CiParityStepStatus -ExitCode 2) -eq 'FAIL') 'unmarked exit 2 is FAIL'
Check ((Get-CiParityStepStatus -ExitCode 2 -AllowUnavailableExit $true) -eq 'SKIPPED') 'explicit tool-unavailable exit 2 is SKIPPED'
Check ((Get-CiParityStepStatus -ExitCode 1 -TimedOut $true) -eq 'FAIL') 'timeout is FAIL'
Check ((Get-CiParityOverallStatus -Steps @([pscustomobject]@{status='PASS'}, [pscustomobject]@{status='SKIPPED'})) -eq 'SKIPPED') 'required skipped step prevents aggregate PASS'
Check ((Get-CiParityOverallStatus -Steps @([pscustomobject]@{status='PASS'}, [pscustomobject]@{status='FAIL'})) -eq 'FAIL') 'failed step dominates aggregate status'
Check ((Get-CiParityOverallStatus -Steps @()) -eq 'FAIL') 'empty aggregate cannot pass'
Check ((Get-CiParityOverallStatus -Steps @([pscustomobject]@{status='UNKNOWN'})) -eq 'FAIL') 'unknown step state cannot pass'
Check ((Get-CiParityOverallStatus -Steps @([pscustomobject]@{status=$null})) -eq 'FAIL') 'null step state cannot pass'
Check ((Get-OpenSpecToolResolution -NpmAvailable $true -NpxAvailable $true) -eq 'AVAILABLE') 'npm and npx resolution is available'
Check ((Get-OpenSpecToolResolution -NpmAvailable $false -NpxAvailable $true) -eq 'UNAVAILABLE') 'missing npm is unavailable'
Check ((Test-OpenSpecToolUnavailable -Output "npm ERR! could not determine executable") -eq $true) 'proven npx bootstrap failure is unavailable'
Check ((Test-OpenSpecToolUnavailable -Output "validation ENOENT: missing project file") -eq $false) 'validator ENOENT text remains a validation failure'
Check ((Test-OpenSpecToolUnavailable -Output "validator exit 2") -eq $false) 'unmarked validator exit text is not a tool skip'

if ($failures -gt 0) { exit 1 }
Write-Host 'All CI-parity contract checks passed.'
exit 0
