[CmdletBinding()]
param(
    [string] $RepoRoot = (Split-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) -Parent)
)

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $RepoRoot 'verify\release\ReleaseCommon.psm1') -Force -DisableNameChecking

$failures = 0
function Check {
    param([bool] $Condition, [string] $Description)
    if ($Condition) { Write-Host "PASS: $Description" } else { Write-Host "FAIL: $Description"; $script:failures++ }
}

# FF-P1-30: Fail-closed rollup contract for privileged-release.ps1
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'PASS' }, [pscustomobject]@{ status = 'REQUIRED-BUT-UNAVAILABLE' })) -eq 'REQUIRED-BUT-UNAVAILABLE') 'REQUIRED-BUT-UNAVAILABLE never rolls up to PASS'
Check ((Get-PrivilegedReleaseExitCode -Status 'REQUIRED-BUT-UNAVAILABLE') -eq 2) 'REQUIRED-BUT-UNAVAILABLE maps to exit code 2'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'PASS' }, [pscustomobject]@{ status = 'BLOCKED_EXTERNAL' }, [pscustomobject]@{ status = 'REQUIRED-BUT-UNAVAILABLE' })) -eq 'BLOCKED_EXTERNAL') 'BLOCKED_EXTERNAL takes precedence over REQUIRED-BUT-UNAVAILABLE'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'FAIL' }, [pscustomobject]@{ status = 'BLOCKED_EXTERNAL' })) -eq 'FAIL') 'FAIL takes precedence over BLOCKED_EXTERNAL'
Check ((Get-PrivilegedReleaseExitCode -Status 'FAIL') -eq 1) 'FAIL maps to exit code 1'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'PASS' }, [pscustomobject]@{ status = 'SKIPPED' })) -eq 'SKIPPED') 'SKIPPED never rolls up to PASS'
Check ((Get-PrivilegedReleaseExitCode -Status 'SKIPPED') -eq 2) 'SKIPPED maps to exit code 2'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'PASS' }, [pscustomobject]@{ status = 'UNKNOWN_STATUS' })) -eq 'FAIL') 'unknown check status fails closed'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @()) -eq 'FAIL') 'empty check list fails closed'
Check ((Get-PrivilegedReleaseRollupStatus -Checks @([pscustomobject]@{ status = 'PASS' })) -eq 'PASS') 'all-PASS checks roll up to PASS'
Check ((Get-PrivilegedReleaseExitCode -Status 'PASS') -eq 0) 'PASS maps to exit code 0'

# Real journal-open diagnostic matcher
Check (Test-JournalOpenDiagnosticText -Text 'codeName=FFDIAG_RAW_VOLUME_OPEN path=\\.\C: state=usn-journal-opened outcome=succeeded privilegeEnabled=1') 'accepts authenticated usn-journal-opened line'
Check (-not (Test-JournalOpenDiagnosticText -Text 'codeName=FFDIAG_RAW_VOLUME_OPEN path=\\.\C: state=raw-volume-open outcome=succeeded privilegeEnabled=1')) 'rejects raw-volume-open without usn-journal-opened'
Check (-not (Test-JournalOpenDiagnosticText -Text 'codeName=FFDIAG_RAW_VOLUME_OPEN path=\\.\C: state=usn-journal-opened outcome=succeeded privilegeEnabled=0')) 'rejects privilegeEnabled=0'
Check (-not (Test-JournalOpenDiagnosticText -Text '')) 'rejects empty log text'

# Verify privileged-release.ps1 itself uses the fail-closed helpers and does not hardcode NOT_SEPARATELY_INSTRUMENTED
$scriptText = Get-Content -LiteralPath (Join-Path $RepoRoot 'verify\release\privileged-release.ps1') -Raw
Check ($scriptText -match 'Get-PrivilegedReleaseRollupStatus') 'privileged-release.ps1 uses Get-PrivilegedReleaseRollupStatus'
Check ($scriptText -match 'Get-PrivilegedReleaseExitCode') 'privileged-release.ps1 uses Get-PrivilegedReleaseExitCode'
Check ($scriptText -match 'Test-JournalOpenDiagnosticText') 'privileged-release.ps1 uses Test-JournalOpenDiagnosticText'
Check ($scriptText -notmatch 'NOT_SEPARATELY_INSTRUMENTED') 'privileged-release.ps1 no longer hardcodes NOT_SEPARATELY_INSTRUMENTED'

Write-Host "Failures: $failures"
exit $(if ($failures -eq 0) { 0 } else { 1 })
