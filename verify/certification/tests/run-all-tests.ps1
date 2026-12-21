[CmdletBinding()]
param(
    [string] $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path,
    [switch] $HeadlessOnly
)

$ErrorActionPreference = 'Stop'

$testDir = Join-Path $RepoRoot 'verify\certification\tests'
$buildDependentTests = @('Test-LongRunCertification.ps1', 'Test-ResourceSoak.ps1')
$testFiles = @(Get-ChildItem -LiteralPath $testDir -Filter "Test-*.ps1" -File | Sort-Object Name)
if ($HeadlessOnly) {
    $testFiles = @($testFiles | Where-Object { $_.Name -notin $buildDependentTests })
}

Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host "Running FastFiles Certification Test Suite ($($testFiles.Count) test suites)" -ForegroundColor Cyan
Write-Host "=================================================================" -ForegroundColor Cyan

$passed = 0
$failed = 0
$pwshPath = (Get-Command pwsh).Source

$parallelTests = @($testFiles | Where-Object { $_.Name -notin $buildDependentTests })
$sequentialTests = @($testFiles | Where-Object { $_.Name -in $buildDependentTests })

if ($parallelTests.Count -gt 0) {
    $parallelResults = @($parallelTests | ForEach-Object -ThrottleLimit 4 -Parallel {
        $t = $_
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $output = @(& $using:pwshPath -NoProfile -NonInteractive -File $t.FullName -RepoRoot $using:RepoRoot 2>&1 |
            ForEach-Object { $_.ToString() })
        $exit = $LASTEXITCODE
        $sw.Stop()
        [pscustomobject]@{
            Name = $t.Name
            ExitCode = $exit
            ElapsedSeconds = [Math]::Round($sw.Elapsed.TotalSeconds, 2)
            Output = $output
        }
    })
    $resultsByName = @{}
    foreach ($r in $parallelResults) { $resultsByName[$r.Name] = $r }

    foreach ($t in $parallelTests) {
        $r = $resultsByName[$t.Name]
        Write-Host "`n>>> Running: $($t.Name) <<<" -ForegroundColor Yellow
        foreach ($line in $r.Output) { Write-Host $line }
        if ($r.ExitCode -eq 0) {
            $passed++
            Write-Host "PASS: $($t.Name) in $($r.ElapsedSeconds)s" -ForegroundColor Green
        } else {
            $failed++
            Write-Host "FAIL: $($t.Name) exited $($r.ExitCode) in $($r.ElapsedSeconds)s" -ForegroundColor Red
        }
    }
}

foreach ($t in $sequentialTests) {
    Write-Host "`n>>> Running: $($t.Name) <<<" -ForegroundColor Yellow
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    & $pwshPath -NoProfile -NonInteractive -File $t.FullName -RepoRoot $RepoRoot
    $exit = $LASTEXITCODE
    $sw.Stop()

    if ($exit -eq 0) {
        $passed++
        Write-Host "PASS: $($t.Name) in $([Math]::Round($sw.Elapsed.TotalSeconds, 2))s" -ForegroundColor Green
    } else {
        $failed++
        Write-Host "FAIL: $($t.Name) exited $exit in $([Math]::Round($sw.Elapsed.TotalSeconds, 2))s" -ForegroundColor Red
    }
}

Write-Host "`n=================================================================" -ForegroundColor Cyan
Write-Host "Certification Test Results: $passed Passed, $failed Failed out of $($testFiles.Count) total" -ForegroundColor $(if ($failed -eq 0) { 'Green' } else { 'Red' })
Write-Host "=================================================================" -ForegroundColor Cyan

if ($failed -gt 0) { exit 1 } else { exit 0 }
