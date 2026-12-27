# verify/check_doc_drift.ps1 -- documentation-drift, line-ending, and boundary guard.
#
# Exit code 0 = PASS, 1 = FAIL. Prints a PASS/FAIL line per check.
#
# Checks:
#  (a) The guidance docs (README.md, AGENTS.md, CODE_INDEX.md) must not contain
#      superseded claims as current statements.
#  (b) No .cpp/.h file under src/ may have mixed line endings (both CRLF and
#      lone LF).
#  (c) Excluded vendor-specific VM-provider terminology must not appear in
#      tracked documentation prose (.md under docs/, openspec/, verify/, plus
#      root guidance .md).
#  (d) Semantic truth contracts (DocTruth.psm1): fenced machine-derived claims
#      in current-facing guidance must match their authoritative executable
#      seams (verifier verbs/exit codes, CMake presets/targets, lifecycle
#      manifest states, snapshot publication source seam); stale
#      current-campaign claims fail closed; orphaned fences fail closed.
#  (e) Repository-hygiene & architectural boundary guardrails (DocTruth.psm1):
#      process-boundary linkage restrictions for FastFiles (no ffindexstore)
#      and FastFilesIndexSvc (no ffindexstore/ffsearch), headless
#      src/ui/include/ffui/ renderer-include purity, and FF_UI_PUBLIC_HEADERS
#      completeness in src/ui/CMakeLists.txt.
#
# Run standalone: pwsh -NoProfile -File verify/check_doc_drift.ps1

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Test-SupersededClaims {
    $failures = 0
    $supersededClaims = @(
        'never LocalSystem',
        'SeBackupPrivilege only',
        'scan calls are stubbed',
        'not yet implemented'
    )
    $docFiles = @('README.md', 'AGENTS.md', 'CODE_INDEX.md')
    foreach ($doc in $docFiles) {
        $path = Join-Path $repoRoot $doc
        if (-not (Test-Path -LiteralPath $path)) {
            Write-Host "FAIL: guidance doc is missing: $doc"
            $failures++
            continue
        }
        $content = [System.IO.File]::ReadAllText($path)
        foreach ($claim in $supersededClaims) {
            if ($content.Contains($claim)) {
                Write-Host "FAIL: $doc contains superseded claim as current text: '$claim'"
                $failures++
            }
        }
    }
    if ($failures -eq 0) {
        Write-Host 'PASS: README.md/AGENTS.md/CODE_INDEX.md contain no superseded claims'
    }
    return $failures
}

function Test-LineEndings {
    $failures = 0
    $fileCount = 0
    $root = Join-Path $repoRoot 'src'
    if (-not [System.IO.Directory]::Exists($root)) {
        Write-Host "FAIL: expected source root is missing: $root"
        return 1
    }
    foreach ($file in [System.IO.Directory]::EnumerateFiles($root, '*', [System.IO.SearchOption]::AllDirectories)) {
        $ext = [System.IO.Path]::GetExtension($file)
        if (-not ($ext.Equals('.cpp', [System.StringComparison]::OrdinalIgnoreCase) -or
                  $ext.Equals('.h', [System.StringComparison]::OrdinalIgnoreCase))) {
            continue
        }
        $fileCount++
        $text = [System.IO.File]::ReadAllText($file)
        if ($text.IndexOf("`r`n", [System.StringComparison]::Ordinal) -ge 0) {
            if ($text.Replace("`r`n", '').IndexOf("`n", [System.StringComparison]::Ordinal) -ge 0) {
                Write-Host "FAIL: mixed line endings (CRLF and lone LF): $file"
                $failures++
            }
        }
    }
    if ($failures -eq 0) {
        Write-Host "PASS: no mixed line endings in $fileCount .cpp/.h files under src/"
    }
    return $failures
}

function Test-ExcludedProviderTerminology {
    $failures = 0
    # hyperv(?!isor) keeps the generic English word "hypervisor" legal while
    # forbidding the vendor technology name in all hyphenations/casings.
    # "VMware"/"VirtualBox" are vendor names outright.
    $regex = [regex]::new('hyper[\s-]*v(?!isor)|vmware|virtualbox',
        [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor
        [System.Text.RegularExpressions.RegexOptions]::Compiled)
    $tracked = @()
    try {
        $tracked = @(git -C $repoRoot ls-files -- ':(icase)docs/*.md' ':(icase)openspec/*.md' ':(icase)verify/*.md' 'README.md' 'AGENTS.md' 'CODE_INDEX.md' 2>$null)
        if ($LASTEXITCODE -ne 0) {
            Write-Host 'FAIL: excluded-provider scan could not enumerate tracked files (git ls-files failed)'
            return 1
        }
    } catch {
        Write-Host 'FAIL: excluded-provider scan could not enumerate tracked files (git ls-files failed)'
        return 1
    }
    if ($tracked.Count -eq 0) {
        Write-Host 'FAIL: excluded-provider scan enumerated zero tracked files (fail-closed, not vacuous PASS)'
        return 1
    }
    $sep = [System.IO.Path]::DirectorySeparatorChar
    $basePrefix = $repoRoot.TrimEnd('\', '/') + $sep
    foreach ($entry in $tracked) {
        $f = $entry.ToString().Replace('\', '/')
        $path = $basePrefix + $f.Replace('/', $sep)
        if (-not [System.IO.File]::Exists($path)) { continue }
        $content = [System.IO.File]::ReadAllText($path)
        if (-not $regex.IsMatch($content)) { continue }
        foreach ($hit in $regex.Matches($content)) {
            $line = 1
            $idx = 0
            while (($idx = $content.IndexOf("`n", $idx)) -ge 0 -and $idx -lt $hit.Index) {
                $line++
                $idx++
            }
            Write-Host ("FAIL: {0}:{1} names excluded vendor-specific VM technology: '{2}'" -f $f, $line, $hit.Value)
            $failures++
        }
    }
    if ($failures -eq 0) {
        Write-Host 'PASS: tracked documentation prose names no excluded vendor-specific VM technology'
    }
    return $failures
}

Import-Module (Join-Path $PSScriptRoot 'core\DocTruth.psm1') -Force

function Test-TruthContracts {
    $findings = @(Get-DocTruthFindings -RepoRoot $repoRoot)
    foreach ($finding in $findings) {
        Write-Host ("FAIL: [truth:{0}] {1} :: {2}" -f $finding.Code, $finding.Surface, $finding.Detail)
    }
    if ($findings.Count -eq 0) {
        Write-Host 'PASS: semantic truth contracts over current-facing guidance'
    }
    return $findings.Count
}

function Test-RepoGuardrails {
    $findings = @(Get-RepoGuardrailFindings -RepoRoot $repoRoot)
    foreach ($finding in $findings) {
        Write-Host ("FAIL: [guardrail:{0}] {1} :: {2}" -f $finding.Code, $finding.Surface, $finding.Detail)
    }
    if ($findings.Count -eq 0) {
        Write-Host 'PASS: process-boundary linkage and headless ffui header guardrails'
    }
    return $findings.Count
}

$failures = 0
$failures += Test-SupersededClaims
$failures += Test-LineEndings
$failures += Test-ExcludedProviderTerminology
$failures += Test-TruthContracts
$failures += Test-RepoGuardrails

if ($failures -eq 0) {
    Write-Host 'PASS: doc-drift, line-ending, truth, and guardrail checks'
    exit 0
}
Write-Host "FAIL: $failures doc-drift/line-ending/truth/guardrail check(s) failed"
exit 1
