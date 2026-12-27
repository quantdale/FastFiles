<#
.SYNOPSIS
    Rejects temporary debug-stall markers from non-test product source.

.DESCRIPTION
    CI invokes this guard before configuring the build. It intentionally scans
    only first-party files under src/; tests and audit/history documents may
    describe the marker without making it part of a production binary.
#>

[CmdletBinding()]
param(
    [string] $RepoRoot = (Split-Path $PSScriptRoot -Parent)
)

$ErrorActionPreference = 'Stop'
$sourceRoot = Join-Path $RepoRoot 'src'
$extensions = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'),
    [System.StringComparer]::OrdinalIgnoreCase
)

if (-not [System.IO.Directory]::Exists($sourceRoot)) {
    Write-Error "Source root is missing: $sourceRoot"
    exit 1
}

$fileCount = 0
$matches = [System.Collections.Generic.List[object]]::new()
foreach ($filePath in [System.IO.Directory]::EnumerateFiles($sourceRoot, '*', [System.IO.SearchOption]::AllDirectories)) {
    $ext = [System.IO.Path]::GetExtension($filePath)
    if (-not $extensions.Contains($ext)) {
        continue
    }
    $fileCount++
    $text = [System.IO.File]::ReadAllText($filePath)
    if ($text.IndexOf('TEMP-DEBUG', [System.StringComparison]::OrdinalIgnoreCase) -lt 0 -and
        $text.IndexOf('DEBUG_STALL', [System.StringComparison]::OrdinalIgnoreCase) -lt 0) {
        continue
    }
    $reader = [System.IO.StringReader]::new($text)
    try {
        $lineNumber = 0
        while ($null -ne ($line = $reader.ReadLine())) {
            $lineNumber++
            if ($line.IndexOf('TEMP-DEBUG', [System.StringComparison]::OrdinalIgnoreCase) -ge 0 -or
                $line.IndexOf('DEBUG_STALL', [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
                $matches.Add([pscustomobject]@{
                    Path       = $filePath
                    LineNumber = $lineNumber
                    Line       = $line
                })
            }
        }
    } finally {
        $reader.Dispose()
    }
}

if ($matches.Count -gt 0) {
    foreach ($match in $matches) {
        Write-Host ("FAIL: production debug marker at {0}:{1}: {2}" -f
            $match.Path, $match.LineNumber, $match.Line.Trim()) -ForegroundColor Red
    }
    exit 1
}

Write-Host ("PASS: no TEMP-DEBUG or DEBUG_STALL markers in {0} production source files" -f $fileCount)
exit 0
