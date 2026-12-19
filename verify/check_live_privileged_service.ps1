<#
.SYNOPSIS
    Verifies live Option A privileged NTFS MFT/USN execution for FastFiles.

.DESCRIPTION
    Read-only runtime check (with isolated temporary LOCALAPPDATA/APPDATA sandbox) that:
      1. Ensures 0 pre-existing FastFiles.exe / FastFilesEngine.exe processes exist in the active session.
      2. Asserts FastFilesIndexSvc is Running from %ProgramFiles%\FastFiles\FastFilesIndexSvc.exe
         with no stale *.matrix-backup files and no stale \FastFiles\FastFilesEngine Scheduled Task.
      3. Asserts Valid Authenticode signatures pinned to .local\workstation-pin.cmake across:
           - %ProgramFiles%\FastFiles\FastFilesIndexSvc.exe
           - %ProgramFiles%\FastFiles\FastFilesEngine.exe
           - %LOCALAPPDATA%\Programs\FastFiles\FastFiles.exe
           - %LOCALAPPDATA%\Programs\FastFiles\FastFilesEngine.exe
      4. Launches %LOCALAPPDATA%\Programs\FastFiles\FastFiles.exe under an isolated temporary
         LOCALAPPDATA/APPDATA sandbox, confirms the spawned FastFilesEngine.exe runs from
         %ProgramFiles%\FastFiles\FastFilesEngine.exe, verifies FFDIAG_ENGINE_CONNECT_SUCCEEDED
         and FFDIAG_ENGINE_STATUS_CHANGED (state=active) in the isolated diagnostics.log,
         cleanly closes the UI, and asserts 0 orphaned FastFiles processes remain.
#>
[CmdletBinding()]
param(
    [string] $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path,
    [int] $TimeoutSeconds = 30
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Resolve-NormalizedPath {
    param([Parameter(Mandatory)] [string] $Path)
    $resolved = $Path.Trim()
    if ($resolved.StartsWith('\\?\UNC\', [StringComparison]::OrdinalIgnoreCase)) {
        $resolved = '\\' + $resolved.Substring(8)
    } elseif ($resolved.StartsWith('\\?\', [StringComparison]::OrdinalIgnoreCase)) {
        $resolved = $resolved.Substring(4)
    }
    return [IO.Path]::GetFullPath($resolved)
}

function Get-SessionFastFilesProcesses {
    param([Parameter(Mandatory)] [int] $SessionId)
    return @(Get-CimInstance -ClassName Win32_Process -Filter "Name='FastFiles.exe' OR Name='FastFilesEngine.exe'" |
        Where-Object { [int]$_.SessionId -eq $SessionId })
}

function Read-SharedTextFile {
    param([Parameter(Mandatory)] [string] $Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        return ''
    }
    $fs = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    try {
        $sr = [IO.StreamReader]::new($fs, [System.Text.Encoding]::UTF8, $true)
        try {
            return $sr.ReadToEnd()
        } finally {
            $sr.Dispose()
        }
    } finally {
        $fs.Dispose()
    }
}

$resolvedRepo = (Resolve-Path -LiteralPath $RepoRoot).Path
$pinPath = Join-Path $resolvedRepo '.local\workstation-pin.cmake'
if (-not (Test-Path -LiteralPath $pinPath -PathType Leaf)) {
    throw "Workstation pin file not found at '$pinPath'. Run .\dev.ps1 install-local-service -Elevate first."
}
$pinText = Get-Content -LiteralPath $pinPath -Raw
$enginePinMatch = [regex]::Match($pinText, 'FASTFILES_ENGINE_SIGNATURE_THUMBPRINT\s+"([0-9A-Fa-f]{40})"')
$svcPinMatch = [regex]::Match($pinText, 'FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT\s+"([0-9A-Fa-f]{40})"')
if (-not $enginePinMatch.Success -or -not $svcPinMatch.Success) {
    throw "Workstation pin file '$pinPath' does not contain valid 40-hex thumbprints."
}
$expectedThumbprint = $enginePinMatch.Groups[1].Value.ToUpperInvariant()
$expectedSvcThumbprint = $svcPinMatch.Groups[1].Value.ToUpperInvariant()
if ($expectedThumbprint -ne $expectedSvcThumbprint) {
    throw "Workstation pin file '$pinPath' has mismatched Engine ($expectedThumbprint) and IndexSvc ($expectedSvcThumbprint) thumbprints."
}

$currentSessionId = (Get-Process -Id $PID).SessionId

# 1. Stop and verify 0 pre-existing FastFiles / FastFilesEngine processes in active session.
$preExisting = @(Get-SessionFastFilesProcesses -SessionId $currentSessionId)
if ($preExisting.Count -gt 0) {
    Write-Host "Stopping $($preExisting.Count) pre-existing FastFiles process(es) in session $currentSessionId..." -ForegroundColor Yellow
    foreach ($proc in $preExisting) {
        Stop-Process -Id ([int]$proc.ProcessId) -Force -ErrorAction SilentlyContinue
    }
    $stopDeadline = [DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $stopDeadline) {
        if (@(Get-SessionFastFilesProcesses -SessionId $currentSessionId).Count -eq 0) {
            break
        }
        Start-Sleep -Milliseconds 150
    }
}
$remainingPreExisting = @(Get-SessionFastFilesProcesses -SessionId $currentSessionId)
if ($remainingPreExisting.Count -gt 0) {
    $desc = ($remainingPreExisting | ForEach-Object { "$($_.Name) (PID $($_.ProcessId))" }) -join ', '
    throw "Pre-existing FastFiles processes could not be cleared in session ${currentSessionId}: $desc"
}
Write-Host "PASS: 0 pre-existing FastFiles.exe / FastFilesEngine.exe processes in session $currentSessionId" -ForegroundColor Green

# 2. Assert FastFilesIndexSvc state, binary path, absence of .matrix-backup, and Scheduled Task hygiene.
$programFilesDir = [IO.Path]::GetFullPath((Join-Path $env:ProgramFiles 'FastFiles'))
$expectedServiceExe = [IO.Path]::GetFullPath((Join-Path $programFilesDir 'FastFilesIndexSvc.exe'))
$expectedPfEngineExe = [IO.Path]::GetFullPath((Join-Path $programFilesDir 'FastFilesEngine.exe'))

$svc = Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue
if ($null -eq $svc) {
    throw 'Service FastFilesIndexSvc is not installed.'
}
if ($svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
    throw "Service FastFilesIndexSvc is not Running (status=$($svc.Status))."
}

$cimSvc = Get-CimInstance -ClassName Win32_Service -Filter "Name='FastFilesIndexSvc'" -ErrorAction SilentlyContinue
$rawPathName = if ($null -ne $cimSvc -and -not [string]::IsNullOrWhiteSpace([string]$cimSvc.PathName)) {
    ([string]$cimSvc.PathName).Trim()
} else {
    ''
}
if ([string]::IsNullOrWhiteSpace($rawPathName)) {
    $qcLines = @(& sc.exe qc FastFilesIndexSvc 2>&1)
    if ($LASTEXITCODE -ne 0) {
        throw "Could not query FastFilesIndexSvc binary path via Win32_Service or sc.exe qc (exit $LASTEXITCODE)."
    }
    foreach ($qcLine in $qcLines) {
        if ([string]$qcLine -match '^\s*BINARY_PATH_NAME\s*:\s*(.+)$') {
            $rawPathName = $Matches[1].Trim()
            break
        }
    }
}
if ([string]::IsNullOrWhiteSpace($rawPathName)) {
    throw 'Could not determine FastFilesIndexSvc BINARY_PATH_NAME via Win32_Service or sc.exe qc.'
}
$serviceBinRaw = if ($rawPathName -match '^"([^"]+)"') {
    $matches[1]
} else {
    ($rawPathName -split '\s+')[0]
}
$actualServiceExe = Resolve-NormalizedPath -Path $serviceBinRaw
if (-not $actualServiceExe.Equals($expectedServiceExe, [StringComparison]::OrdinalIgnoreCase)) {
    throw "FastFilesIndexSvc PathName '$actualServiceExe' does not match expected '$expectedServiceExe'."
}

$backupFiles = @(Get-ChildItem -LiteralPath $programFilesDir -Filter '*.matrix-backup' -File -Force -ErrorAction SilentlyContinue)
if ($backupFiles.Count -gt 0) {
    $backupList = ($backupFiles | ForEach-Object { $_.FullName }) -join ', '
    throw "Stale backup file(s) remain in '${programFilesDir}': $backupList"
}

if (Get-Command Get-ScheduledTask -ErrorAction SilentlyContinue) {
    $task = Get-ScheduledTask -TaskPath '\FastFiles\' -TaskName 'FastFilesEngine' -ErrorAction SilentlyContinue
    if ($null -ne $task) {
        $pfPrefix = $programFilesDir.TrimEnd('\') + '\'
        foreach ($action in @($task.Actions)) {
            if ($null -ne $action -and $action.PSObject.Properties['Execute'] -and -not [string]::IsNullOrWhiteSpace([string]$action.Execute)) {
                $expanded = [Environment]::ExpandEnvironmentVariables([string]$action.Execute).Trim().Trim('"')
                $resolvedTaskExe = Resolve-NormalizedPath -Path $expanded
                if (-not $resolvedTaskExe.StartsWith($pfPrefix, [StringComparison]::OrdinalIgnoreCase)) {
                    throw "Stale scheduled task \FastFiles\FastFilesEngine points outside '${programFilesDir}': '$resolvedTaskExe'"
                }
            }
        }
    }
}
Write-Host "PASS: FastFilesIndexSvc is Running from '$actualServiceExe' (no .matrix-backup residue)" -ForegroundColor Green

# 3. Assert Valid Authenticode signature + pinned thumbprint on all 4 deployed binaries.
$localProgramsDir = [IO.Path]::GetFullPath((Join-Path $env:LOCALAPPDATA 'Programs\FastFiles'))
$expectedLocalUiExe = [IO.Path]::GetFullPath((Join-Path $localProgramsDir 'FastFiles.exe'))
$expectedLocalEngineExe = [IO.Path]::GetFullPath((Join-Path $localProgramsDir 'FastFilesEngine.exe'))

$deployedBinaries = @(
    $expectedServiceExe,
    $expectedPfEngineExe,
    $expectedLocalUiExe,
    $expectedLocalEngineExe
)
foreach ($binPath in $deployedBinaries) {
    if (-not (Test-Path -LiteralPath $binPath -PathType Leaf)) {
        throw "Required deployed binary is missing: '$binPath'."
    }
    $sig = Get-AuthenticodeSignature -FilePath $binPath
    if ($sig.Status -ne 'Valid' -or $null -eq $sig.SignerCertificate) {
        throw "Authenticode signature invalid for '$binPath' (Status=$($sig.Status))."
    }
    $actualThumb = $sig.SignerCertificate.Thumbprint.ToUpperInvariant()
    if ($actualThumb -ne $expectedThumbprint) {
        throw "Thumbprint mismatch on '$binPath': expected $expectedThumbprint, got $actualThumb."
    }
    if ($sig.SignerCertificate.Subject -notmatch 'CN=FastFiles Local Workstation') {
        throw "Unexpected certificate subject on '$binPath': '$($sig.SignerCertificate.Subject)'."
    }
}
Write-Host "PASS: Valid Authenticode signatures [$expectedThumbprint] verified on all 4 deployed binaries" -ForegroundColor Green

# 4. Launch %LOCALAPPDATA%\Programs\FastFiles\FastFiles.exe in an isolated sandbox profile.
$sandboxRoot = Join-Path ([IO.Path]::GetTempPath()) (
    'FastFiles-live-svc-' + $PID + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$sandboxLocal = Join-Path $sandboxRoot 'Local'
$sandboxAppData = Join-Path $sandboxRoot 'Roaming'
New-Item -ItemType Directory -Path $sandboxLocal -Force | Out-Null
New-Item -ItemType Directory -Path $sandboxAppData -Force | Out-Null

$uiProc = $null
$checkSucceeded = $false
try {
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $expectedLocalUiExe
    $psi.WorkingDirectory = $localProgramsDir
    $psi.UseShellExecute = $false
    $psi.Environment['LOCALAPPDATA'] = $sandboxLocal
    $psi.Environment['APPDATA'] = $sandboxAppData

    $uiProc = [System.Diagnostics.Process]::Start($psi)
    if ($null -eq $uiProc) {
        throw "Failed to launch '$expectedLocalUiExe'."
    }

    $diagLogPath = Join-Path $sandboxLocal 'FastFiles\logs\diagnostics.log'
    $verifiedEnginePath = $false
    $sawConnectSucceeded = $false
    $sawActiveStatus = $false
    $lastLogText = ''

    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        if ($uiProc.HasExited) {
            $lastLogText = Read-SharedTextFile -Path $diagLogPath
            throw "FastFiles.exe exited prematurely with code $($uiProc.ExitCode). Diagnostics:`n$lastLogText"
        }

        $sessionEngines = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='FastFilesEngine.exe'" |
            Where-Object { [int]$_.SessionId -eq $currentSessionId })
        foreach ($eng in $sessionEngines) {
            if ([string]::IsNullOrWhiteSpace([string]$eng.ExecutablePath)) {
                continue
            }
            $engPath = Resolve-NormalizedPath -Path ([string]$eng.ExecutablePath)
            if (-not $engPath.Equals($expectedPfEngineExe, [StringComparison]::OrdinalIgnoreCase)) {
                throw "Spawned FastFilesEngine.exe path '$engPath' did not resolve to expected '$expectedPfEngineExe'."
            }
            $verifiedEnginePath = $true
        }

        if (Test-Path -LiteralPath $diagLogPath -PathType Leaf) {
            $lastLogText = Read-SharedTextFile -Path $diagLogPath
            if ($lastLogText -match '(?m)(?:codeName=FFDIAG_ENGINE_CONNECT_SUCCEEDED\b|"codeName":"FFDIAG_ENGINE_CONNECT_SUCCEEDED")') {
                $sawConnectSucceeded = $true
            }
            if ($lastLogText -match '(?m)^.*\bcodeName=FFDIAG_ENGINE_STATUS_CHANGED\b.*\bstate=active\b' -or
                $lastLogText -match '(?m)^.*"codeName":"FFDIAG_ENGINE_STATUS_CHANGED".*"state":"active"') {
                $sawActiveStatus = $true
            }
        }

        if ($verifiedEnginePath -and $sawConnectSucceeded -and $sawActiveStatus) {
            break
        }
        Start-Sleep -Milliseconds 200
    }

    if (-not ($verifiedEnginePath -and $sawConnectSucceeded -and $sawActiveStatus)) {
        $tail = if ($lastLogText) { ($lastLogText -split "`r?`n" | Select-Object -Last 30) -join "`n" } else { '<diagnostics.log empty or missing>' }
        throw ("Live privileged service verification timed out after ${TimeoutSeconds}s " +
               "(verifiedEnginePath=$verifiedEnginePath, sawConnectSucceeded=$sawConnectSucceeded, sawActiveStatus=$sawActiveStatus). " +
               "Diagnostics tail:`n$tail")
    }
    Write-Host "PASS: Spawned '$expectedPfEngineExe', FFDIAG_ENGINE_CONNECT_SUCCEEDED + FFDIAG_ENGINE_STATUS_CHANGED (state=active) observed" -ForegroundColor Green

    # Cleanly close UI and wait for UI + --ui-owned engine shutdown (2s grace + teardown).
    $handleDeadline = [DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $handleDeadline -and -not $uiProc.HasExited) {
        $uiProc.Refresh()
        if ($uiProc.MainWindowHandle -ne [IntPtr]::Zero) {
            break
        }
        Start-Sleep -Milliseconds 100
    }
    if (-not $uiProc.HasExited) {
        if (-not $uiProc.CloseMainWindow()) {
            throw 'CloseMainWindow() returned false for FastFiles.exe; unable to request clean UI shutdown.'
        }
        if (-not $uiProc.WaitForExit(10000)) {
            throw 'FastFiles.exe did not exit cleanly within 10 seconds after CloseMainWindow().'
        }
    }

    $orphanDeadline = [DateTime]::UtcNow.AddSeconds(12)
    while ([DateTime]::UtcNow -lt $orphanDeadline) {
        if (@(Get-SessionFastFilesProcesses -SessionId $currentSessionId).Count -eq 0) {
            break
        }
        Start-Sleep -Milliseconds 200
    }
    $orphans = @(Get-SessionFastFilesProcesses -SessionId $currentSessionId)
    if ($orphans.Count -gt 0) {
        $orphanDesc = ($orphans | ForEach-Object { "$($_.Name) (PID $($_.ProcessId))" }) -join ', '
        throw "Orphaned FastFiles process(es) remained in session $currentSessionId after clean exit: $orphanDesc"
    }
    Write-Host "PASS: Clean UI shutdown left 0 orphaned FastFiles.exe / FastFilesEngine.exe processes" -ForegroundColor Green
    $checkSucceeded = $true
} finally {
    if (-not $checkSucceeded) {
        if ($null -ne $uiProc -and -not $uiProc.HasExited) {
            Stop-Process -Id $uiProc.Id -Force -ErrorAction SilentlyContinue
        }
        foreach ($proc in @(Get-SessionFastFilesProcesses -SessionId $currentSessionId)) {
            Stop-Process -Id ([int]$proc.ProcessId) -Force -ErrorAction SilentlyContinue
        }
    }
    if (Test-Path -LiteralPath $sandboxRoot) {
        Remove-Item -LiteralPath $sandboxRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Write-Host 'PASS: Live privileged NTFS MFT/USN service verification succeeded.' -ForegroundColor Green
exit 0
