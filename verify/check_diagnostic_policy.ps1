<#
.SYNOPSIS
    Verifies that the unsigned-authentication diagnostic escape hatch is
    explicitly limited to disposable Debug builds.

.DESCRIPTION
    The CMake guard is the enforcement point. This source/configuration check
    makes the shipped-build policy reviewable in CI and catches an accidentally
    enabled option in an existing Release or release-test cache.
#>

[CmdletBinding()]
param(
    [string] $RepoRoot = (Split-Path $PSScriptRoot -Parent)
)

$ErrorActionPreference = 'Stop'
$failures = 0

function Check {
    param([bool] $Condition, [string] $Description)
    if ($Condition) {
        Write-Host "PASS: $Description"
    } else {
        Write-Host "FAIL: $Description"
        $script:failures++
    }
}

$repoRootFull = [System.IO.Path]::GetFullPath($RepoRoot)
$setupPath = [System.IO.Path]::Combine($repoRootFull, 'src', 'setup', 'CMakeLists.txt')
$setupText = [System.IO.File]::ReadAllText($setupPath)
$rootCMakeText = [System.IO.File]::ReadAllText([System.IO.Path]::Combine($repoRootFull, 'CMakeLists.txt'))
Check ($rootCMakeText -match 'FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED may only be enabled') `
    'top-level CMake rejects the diagnostic escape hatch before release-pin evaluation'
Check ($setupText -match 'FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED may only be enabled') `
    'CMake has an explicit shipped-build diagnostic escape-hatch rejection'
Check ($setupText -match 'CMAKE_BUILD_TYPE STREQUAL "Debug"' -and $setupText -match 'FASTFILES_RELEASE_TEST_BUILD') `
    'the escape hatch is limited to Debug and excluded from release-test builds'
Check ($setupText -match 'target_compile_definitions\(ffsetup PRIVATE FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED\)') `
    'the production setup seam is the only shipped target carrying the diagnostic definition'
Check ($rootCMakeText -notmatch 'target_compile_definitions\([^)]*FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED' -and
       @($setupText -split "`r?`n" | Where-Object { $_ -match 'target_compile_definitions\(' -and $_ -notmatch 'target_compile_definitions\(ffsetup\b' -and $_ -match 'FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED' }).Count -eq 0) `
    'no unrelated application target receives the diagnostic definition'

$allowedCmakeFiles = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('CMakeLists.txt', 'src/setup/CMakeLists.txt'),
    [System.StringComparer]::OrdinalIgnoreCase
)
$skippedDirs = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('.git', '.local', 'build', 'out', 'third_party'),
    [System.StringComparer]::OrdinalIgnoreCase
)
$skippedRelDirs = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('verify/runs', 'verify/baselines', 'verify/.signing'),
    [System.StringComparer]::OrdinalIgnoreCase
)
$verifyDirPrefix = [System.IO.Path]::Combine($repoRootFull, 'verify') + [System.IO.Path]::DirectorySeparatorChar
$unexpectedCmakeHits = [System.Collections.Generic.List[string]]::new()
$dirQueue = [System.Collections.Generic.Queue[string]]::new()
$dirQueue.Enqueue($repoRootFull)
while ($dirQueue.Count -gt 0) {
    $currentDir = $dirQueue.Dequeue()
    foreach ($subDir in [System.IO.Directory]::EnumerateDirectories($currentDir)) {
        $leaf = [System.IO.Path]::GetFileName($subDir)
        if ($skippedDirs.Contains($leaf)) { continue }
        if ($subDir.StartsWith($verifyDirPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
            $relDir = [System.IO.Path]::GetRelativePath($repoRootFull, $subDir).Replace('\', '/')
            if ($skippedRelDirs.Contains($relDir)) { continue }
        }
        $dirQueue.Enqueue($subDir)
    }
    $cmakeFile = [System.IO.Path]::Combine($currentDir, 'CMakeLists.txt')
    if ([System.IO.File]::Exists($cmakeFile)) {
        $text = [System.IO.File]::ReadAllText($cmakeFile)
        if ($text.IndexOf('FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED', [System.StringComparison]::Ordinal) -ge 0) {
            $rel = [System.IO.Path]::GetRelativePath($repoRootFull, $cmakeFile).Replace('\', '/')
            if (-not $allowedCmakeFiles.Contains($rel)) {
                $unexpectedCmakeHits.Add($rel)
            }
        }
    }
}
Check ($unexpectedCmakeHits.Count -eq 0) `
    ("no non-allowlisted CMakeLists.txt references FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED" + $(if ($unexpectedCmakeHits.Count -gt 0) { " (found: $($unexpectedCmakeHits -join ', '))" } else { '' }))

$allowedSrcFiles = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('src/setup/src/AuthenticodeVerification.cpp'),
    [System.StringComparer]::OrdinalIgnoreCase
)
$srcExtensions = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@('.cpp', '.h', '.hpp', '.c'),
    [System.StringComparer]::OrdinalIgnoreCase
)
$unexpectedSrcHits = [System.Collections.Generic.List[string]]::new()
$srcRoot = [System.IO.Path]::Combine($repoRootFull, 'src')
foreach ($srcFile in [System.IO.Directory]::EnumerateFiles($srcRoot, '*', [System.IO.SearchOption]::AllDirectories)) {
    $ext = [System.IO.Path]::GetExtension($srcFile)
    if (-not $srcExtensions.Contains($ext)) { continue }
    $text = [System.IO.File]::ReadAllText($srcFile)
    if ($text.IndexOf('FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED', [System.StringComparison]::Ordinal) -ge 0) {
        $rel = [System.IO.Path]::GetRelativePath($repoRootFull, $srcFile).Replace('\', '/')
        if (-not $allowedSrcFiles.Contains($rel)) {
            $unexpectedSrcHits.Add($rel)
        }
    }
}
Check ($unexpectedSrcHits.Count -eq 0) `
    ("no non-allowlisted source file under src/ references FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED" + $(if ($unexpectedSrcHits.Count -gt 0) { " (found: $($unexpectedSrcHits -join ', '))" } else { '' }))

$presets = [System.IO.File]::ReadAllText([System.IO.Path]::Combine($repoRootFull, 'CMakePresets.json')) | ConvertFrom-Json
foreach ($presetName in @('release', 'release-test')) {
    $preset = @($presets.configurePresets | Where-Object name -eq $presetName) | Select-Object -First 1
    $diagnosticProperty = if ($preset) {
        @($preset.cacheVariables.PSObject.Properties | Where-Object Name -eq 'FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED')
    } else {
        @([pscustomobject]@{ Name = 'missing-preset' })
    }
    Check ($preset -and $diagnosticProperty.Count -eq 0) "$presetName preset does not enable the diagnostic escape hatch"
}

$workflowPath = [System.IO.Path]::Combine($repoRootFull, '.github', 'workflows', 'ci.yml')
$workflowText = [System.IO.File]::ReadAllText($workflowPath)
Check ($workflowText -match 'verify/check_diagnostic_policy\.ps1') 'hosted CI invokes the diagnostic policy source gate'

foreach ($buildName in @('release', 'release-test')) {
    $cachePath = [System.IO.Path]::Combine($repoRootFull, 'build', $buildName, 'CMakeCache.txt')
    if ([System.IO.File]::Exists($cachePath)) {
        $cacheText = [System.IO.File]::ReadAllText($cachePath)
        Check ($cacheText -notmatch 'FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED:BOOL=ON') `
            "$buildName cache does not enable the diagnostic escape hatch"
    } else {
        Write-Host "INFO: $buildName cache is absent; CMake source guard remains the enforcement evidence."
    }
}

Write-Host "Failures: $failures"
exit $(if ($failures -eq 0) { 0 } else { 1 })
