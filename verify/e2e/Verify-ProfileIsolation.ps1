<#
.SYNOPSIS
    Verifies R4 profile and index isolation for FastFilesEngine and verification scripts.

.DESCRIPTION
    1. Snapshots real $env:LOCALAPPDATA\FastFiles (existence, paths, lengths, timestamps, hashes).
    2. Launches FastFilesEngine.exe under overridden temporary LOCALAPPDATA / APPDATA
       with isolated --ui-owned, --ui-pipe, and --snapshot-prefix arguments.
    3. Confirms index.db is created inside the temporary sandbox and real
       $env:LOCALAPPDATA\FastFiles is completely untouched before vs after.
    4. Runs PowerShell AST parser validation across dev.ps1 and the isolated
       verification scripts/modules.
#>
[CmdletBinding()]
param(
    [string] $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path,
    [string] $EngineExe = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$resolvedRepo = (Resolve-Path -LiteralPath $RepoRoot).Path
if ([string]::IsNullOrWhiteSpace($EngineExe)) {
    foreach ($candidate in @(
        (Join-Path $resolvedRepo 'build\debug\src\engine\FastFilesEngine.exe'),
        (Join-Path $resolvedRepo 'build\debug-diagnostic\src\engine\FastFilesEngine.exe'),
        (Join-Path $resolvedRepo 'build\release-test\src\engine\FastFilesEngine.exe')
    )) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            $EngineExe = $candidate
            break
        }
    }
}
if ([string]::IsNullOrWhiteSpace($EngineExe) -or -not (Test-Path -LiteralPath $EngineExe -PathType Leaf)) {
    Write-Error "FastFilesEngine.exe not found. Build target FastFilesEngine first."
    exit 3
}
$resolvedEngine = [IO.Path]::GetFullPath($EngineExe)

function Get-DirectorySnapshot {
    param([string] $RootPath)
    if (-not (Test-Path -LiteralPath $RootPath -PathType Container)) {
        return @{}
    }
    $map = @{}
    $prefix = $RootPath.TrimEnd('\') + '\'
    foreach ($file in (Get-ChildItem -LiteralPath $RootPath -Recurse -File -Force)) {
        $rel = $file.FullName.Substring($prefix.Length)
        $hash = ''
        try {
            $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256 -ErrorAction Stop).Hash
        } catch {
            $hash = 'locked-or-unreadable'
        }
        $map[$rel] = ('{0}|{1}|{2}' -f $file.Length, $file.LastWriteTimeUtc.Ticks, $hash)
    }
    return $map
}

function Compare-Snapshots {
    param(
        [hashtable] $Before,
        [hashtable] $After
    )
    $diffs = @()
    foreach ($key in $Before.Keys) {
        if (-not $After.ContainsKey($key)) {
            $diffs += "Removed: $key"
        } elseif ($Before[$key] -ne $After[$key]) {
            $diffs += "Modified: $key"
        }
    }
    foreach ($key in $After.Keys) {
        if (-not $Before.ContainsKey($key)) {
            $diffs += "Added: $key"
        }
    }
    return $diffs
}

$realLocalFastFiles = Join-Path $env:LOCALAPPDATA 'FastFiles'
$beforeSnapshot = Get-DirectorySnapshot -RootPath $realLocalFastFiles

$sandboxRoot = Join-Path ([IO.Path]::GetTempPath()) (
    'FastFiles-profile-isolation-' + $PID + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$sandboxLocal = Join-Path $sandboxRoot 'Local'
$sandboxAppData = Join-Path $sandboxRoot 'Roaming'
New-Item -ItemType Directory -Path $sandboxLocal -Force | Out-Null
New-Item -ItemType Directory -Path $sandboxAppData -Force | Out-Null

$helperProc = $null
$engineProc = $null
try {
    $pwshExe = (Get-Process -Id $PID).Path
    $helperProc = Start-Process -FilePath $pwshExe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep -Seconds 30') `
        -WindowStyle Hidden -PassThru

    $uniqueId = "$PID-$(([guid]::NewGuid().ToString('N').Substring(0, 8)))"
    $pipeName = "\\.\pipe\FastFiles.Test.Isolation.$uniqueId"
    $snapshotPrefix = "Local\FastFiles.Test.Isolation.$uniqueId"

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $resolvedEngine
    $psi.Arguments = "--ui-owned $($helperProc.Id) --ui-pipe `"$pipeName`" --snapshot-prefix `"$snapshotPrefix`""
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.Environment['LOCALAPPDATA'] = $sandboxLocal
    $psi.Environment['APPDATA'] = $sandboxAppData

    $engineProc = [System.Diagnostics.Process]::Start($psi)
    if ($null -eq $engineProc) {
        throw "Failed to launch FastFilesEngine.exe at '$resolvedEngine'."
    }

    $sandboxDb = Join-Path $sandboxLocal 'FastFiles\index.db'
    $deadline = (Get-Date).AddSeconds(10)
    while ((Get-Date) -lt $deadline) {
        if ($engineProc.HasExited) {
            throw "FastFilesEngine.exe exited unexpectedly with code $($engineProc.ExitCode) before creating sandbox index.db."
        }
        if (Test-Path -LiteralPath $sandboxDb -PathType Leaf) {
            break
        }
        Start-Sleep -Milliseconds 100
    }

    if (-not (Test-Path -LiteralPath $sandboxDb -PathType Leaf)) {
        throw "Sandbox index.db was not created at '$sandboxDb'."
    }
    Write-Host "PASS: FastFilesEngine created index.db inside isolated LOCALAPPDATA sandbox ($sandboxDb)"

    # Terminate the --ui-owned parent helper so FastFilesEngine exits cleanly.
    if ($helperProc -and -not $helperProc.HasExited) {
        Stop-Process -Id $helperProc.Id -Force -ErrorAction SilentlyContinue
        $helperProc.WaitForExit(3000) | Out-Null
    }
    if ($engineProc -and -not $engineProc.HasExited) {
        $null = $engineProc.WaitForExit(8000)
    }
    if ($engineProc -and -not $engineProc.HasExited) {
        Stop-Process -Id $engineProc.Id -Force -ErrorAction SilentlyContinue
        $engineProc.WaitForExit(3000) | Out-Null
    }

    $afterSnapshot = Get-DirectorySnapshot -RootPath $realLocalFastFiles
    $diffs = @(Compare-Snapshots -Before $beforeSnapshot -After $afterSnapshot)
    if ($diffs.Count -gt 0) {
        throw ("Real '$realLocalFastFiles' was mutated during isolated run: " + ($diffs -join '; '))
    }
    Write-Host "PASS: Real '$realLocalFastFiles' remained completely untouched"

    # Syntax / AST validation on dev.ps1 and verification scripts/modules.
    $scriptsToParse = @(
        (Join-Path $resolvedRepo 'dev.ps1'),
        (Join-Path $resolvedRepo 'verify\capabilities\windows-ui-visual-validation\VisualValidation.psm1'),
        (Join-Path $resolvedRepo 'verify\capabilities\windows-ui-automation-validation\UiAutomationValidation.psm1'),
        (Join-Path $resolvedRepo 'verify\e2e\Run-FastFilesE2E.ps1'),
        (Join-Path $resolvedRepo 'verify\e2e\FastFilesE2E.psm1'),
        $PSCommandPath
    )
    foreach ($scriptPath in $scriptsToParse) {
        if (-not (Test-Path -LiteralPath $scriptPath -PathType Leaf)) {
            throw "Expected PowerShell file missing: $scriptPath"
        }
        $tokens = $null
        $parseErrors = $null
        [void][System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$parseErrors)
        if ($parseErrors -and $parseErrors.Count -gt 0) {
            $msgs = ($parseErrors | ForEach-Object { "$($_.Extent.StartLineNumber): $($_.Message)" }) -join '; '
            throw "PowerShell syntax error in '$scriptPath': $msgs"
        }
    }
    Write-Host ("PASS: PowerShell syntax check passed for {0} scripts/modules" -f $scriptsToParse.Count)
} finally {
    if ($engineProc -and -not $engineProc.HasExited) {
        Stop-Process -Id $engineProc.Id -Force -ErrorAction SilentlyContinue
    }
    if ($helperProc -and -not $helperProc.HasExited) {
        Stop-Process -Id $helperProc.Id -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path -LiteralPath $sandboxRoot) {
        Remove-Item -LiteralPath $sandboxRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

exit 0
