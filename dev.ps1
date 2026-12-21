<#
FastFiles developer entry point. It discovers a VC-capable Visual Studio
installation, imports its x64 build environment, and keeps the normal build,
test, run, fixture, and diagnostics commands in one place.
#>
[CmdletBinding()]
param(
    [ValidateSet('help', 'doctor', 'check', 'setup', 'bootstrap', 'configure', 'build', 'run',
                 'deploy-local', 'install-local', 'install-local-service', 'uninstall-local-service',
                 'verify-live-service',
                 'test', 'test-fast', 'test-e2e', 'test-full',
                 'dogfood', 'clean', 'rebuild', 'package', 'logs', 'stop',
                 'fixture', 'fixture-clean')]
    [string] $Command = 'doctor',
    [ValidateSet('debug', 'debug-diagnostic', 'release', 'release-test', 'local-release', 'analyze', 'asan')]
    [string] $Preset = '',
    [string] $Target = '',
    [string] $Filter = '',
    [int] $Parallel = 0,
    [ValidateRange(1, 20)]
    [int] $LifecycleIterations = 2,
    [switch] $Build,
    [switch] $SkipBuild,
    [switch] $ResetFixture,
    [switch] $Gallery,
    [switch] $Elevate,
    [switch] $ForceRegenerateCert,
    [switch] $SkipPrep,
    [string] $CallerUser = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = [IO.Path]::GetFullPath($PSScriptRoot)
if (-not (Test-Path -LiteralPath (Join-Path $repoRoot 'CMakeLists.txt') -PathType Leaf)) {
    throw "FastFiles repository root was not found at '$repoRoot'."
}

$toolchainModule = Join-Path $repoRoot 'verify/core/Toolchain.psm1'
$toolchain = $null
$script:PendingExitCode = $null

function Stop-FastFilesWithExitCode {
    param(
        [Parameter(Mandatory)] [int] $ExitCode,
        [Parameter(Mandatory)] [string] $Message
    )
    $script:PendingExitCode = if ($ExitCode -ne 0) { $ExitCode } else { 1 }
    throw $Message
}

function Initialize-FastFilesToolchain {
    if ($null -ne $script:toolchain) {
        return $script:toolchain
    }

    if (-not (Test-Path -LiteralPath $toolchainModule -PathType Leaf)) {
        throw "Toolchain discovery module is missing: '$toolchainModule'."
    }
    Import-Module $toolchainModule -Force

    $found = Find-VSToolchain
    if ($null -eq $found) {
        throw ('No complete VC-capable Visual Studio installation with CMake, Ninja, and CTest was found. ' +
               'Install the Desktop development with C++ workload, including CMake tools for Windows.')
    }
    Enter-DevEnvironment -Toolchain $found -Arch 'x64' | Out-Null
    $script:toolchain = $found
    return $script:toolchain
}

function Invoke-FastFilesTool {
    param(
        [Parameter(Mandatory)] [string] $FilePath,
        [Parameter(Mandatory)] [string[]] $Arguments,
        [Parameter(Mandatory)] [string] $Label
    )

    & $FilePath @Arguments
    $exitCode = $LASTEXITCODE
    if ($exitCode -ne 0) {
        Stop-FastFilesWithExitCode -ExitCode $exitCode -Message "$Label failed with exit code $exitCode."
    }
}

function Invoke-FastFilesCMake {
    param([Parameter(Mandatory)] [string[]] $Arguments)
    $null = Initialize-FastFilesToolchain
    Invoke-FastFilesTool -FilePath $script:toolchain.CMakeExe -Arguments $Arguments `
        -Label ('cmake ' + ($Arguments -join ' '))
}

function Get-FastFilesBuildPreset {
    if (-not [string]::IsNullOrWhiteSpace($Preset)) {
        return $Preset
    }
    if ($Command -in @('run', 'test-e2e', 'dogfood')) {
        return 'debug-diagnostic'
    }
    if ($Command -in @('package', 'deploy-local')) {
        return 'release-test'
    }
    return 'debug'
}

function Get-FastFilesBuildDirectory {
    param([Parameter(Mandatory)] [string] $BuildPreset)
    return [IO.Path]::GetFullPath((Join-Path $repoRoot ('build\' + $BuildPreset)))
}

function Ensure-FastFilesConfigured {
    param([Parameter(Mandatory)] [string] $BuildPreset)
    if ($BuildPreset -eq 'local-release') {
        $null = Invoke-PrepareLocalServiceBuild -ConfigureOnly
        return
    }
    $buildDirectory = Get-FastFilesBuildDirectory -BuildPreset $BuildPreset
    if (-not (Test-Path -LiteralPath (Join-Path $buildDirectory 'CMakeCache.txt') -PathType Leaf)) {
        Write-Host "Configuring preset '$BuildPreset'..." -ForegroundColor Yellow
        Invoke-FastFilesCMake -Arguments @('--preset', $BuildPreset)
    }
}

function Build-FastFiles {
    param(
        [Parameter(Mandatory)] [string] $BuildPreset,
        [string[]] $BuildTarget = @()
    )
    $requestedTargets = @($BuildTarget | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    if ($BuildPreset -eq 'local-release') {
        $targets = if ($requestedTargets.Count -gt 0) {
            $requestedTargets
        } else {
            @('FastFiles', 'FastFilesEngine', 'FastFilesIndexSvc')
        }
        $null = Invoke-PrepareLocalServiceBuild -Targets $targets
        return
    }
    Ensure-FastFilesConfigured -BuildPreset $BuildPreset
    $arguments = @('--build', '--preset', $BuildPreset)
    if ($requestedTargets.Count -gt 0) {
        $arguments += @('--target') + $requestedTargets
    }
    if ($Parallel -gt 0) {
        $arguments += @('--parallel', [string]$Parallel)
    }
    Write-Host "Building '$BuildPreset'..." -ForegroundColor Yellow
    Invoke-FastFilesCMake -Arguments $arguments
}

function Get-FastFilesBuildTargets {
    param([Parameter(Mandatory)] [string] $BuildPreset)
    Ensure-FastFilesConfigured -BuildPreset $BuildPreset | Out-Host
    $prevEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        if ($BuildPreset -eq 'local-release') {
            $buildDirectory = Get-FastFilesBuildDirectory -BuildPreset 'local-release'
            $help = & $script:toolchain.CMakeExe '--build' $buildDirectory '--target' 'help' 2>&1
        } else {
            $help = & $script:toolchain.CMakeExe '--build' '--preset' $BuildPreset '--target' 'help' 2>&1
        }
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($exitCode -ne 0) {
        Stop-FastFilesWithExitCode -ExitCode $exitCode -Message "Could not inspect the '$BuildPreset' build targets."
    }
    $targets = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($line in @($help)) {
        $m = [regex]::Match([string]$line, '^\s*([^\s:]+)(?:\s|:|$)')
        if ($m.Success) {
            $null = $targets.Add($m.Groups[1].Value)
        }
    }
    return ,$targets
}

function Test-FastFilesBuildTarget {
    param(
        [Parameter(Mandatory)] [string] $BuildPreset,
        [Parameter(Mandatory)] [string] $BuildTarget
    )
    $targets = Get-FastFilesBuildTargets -BuildPreset $BuildPreset
    return $targets.Contains($BuildTarget)
}

function Get-FastFilesCTestParallelCount {
    if ($Parallel -gt 0) {
        return $Parallel
    }
    return [Math]::Min(8, [Math]::Max(2, [Environment]::ProcessorCount))
}

function Get-FastFilesMatchingCTestNames {
    param(
        [Parameter(Mandatory)] [string] $TestDirectory,
        [Parameter(Mandatory)] [string] $TestFilter
    )
    $prevEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $lines = @(& $script:toolchain.CTestExe '--test-dir' $TestDirectory '-N' '-R' $TestFilter 2>&1)
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($exitCode -ne 0) {
        return @()
    }
    $names = New-Object 'System.Collections.Generic.List[string]'
    foreach ($line in $lines) {
        $m = [regex]::Match([string]$line, '^\s*Test\s+#\d+:\s+(.+?)\s*$')
        if ($m.Success) {
            $names.Add($m.Groups[1].Value.Trim())
        }
    }
    return $names.ToArray()
}

function Test-IsCTestOnlyPowerShellTest {
    param([Parameter(Mandatory)] [string] $TestName)
    return ($TestName -match '(_ps_tests$|^ffdoc_.*_tests$|^ffsource_provenance_.*|^ffbuild_identity_freshness_tests$)')
}

function Invoke-FastFilesCTest {
    param(
        [Parameter(Mandatory)] [string] $BuildPreset,
        [string] $TestFilter = '',
        [string] $Label = ''
    )
    $testDirectory = Get-FastFilesBuildDirectory -BuildPreset $BuildPreset
    $jobs = Get-FastFilesCTestParallelCount
    $ctestArgs = @('--test-dir', $testDirectory, '-j', [string]$jobs, '--output-on-failure', '--no-tests=error')
    if (-not [string]::IsNullOrWhiteSpace($TestFilter)) {
        $ctestArgs += @('-R', $TestFilter)
    }
    $effectiveLabel = if (-not [string]::IsNullOrWhiteSpace($Label)) {
        $Label
    } elseif (-not [string]::IsNullOrWhiteSpace($TestFilter)) {
        "CTest '$BuildPreset' ($TestFilter)"
    } else {
        "CTest '$BuildPreset'"
    }

    $captured = New-Object 'System.Collections.Generic.List[string]'
    $prevEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        & $script:toolchain.CTestExe @ctestArgs 2>&1 | ForEach-Object {
            $line = if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { [string]$_ }
            $captured.Add($line)
            $line
        }
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }

    if ($exitCode -ne 0) {
        $failedTests = New-Object 'System.Collections.Generic.List[string]'
        $inFailedSection = $false
        foreach ($line in $captured) {
            if ($line -match '^\s*The following tests FAILED:\s*$') {
                $inFailedSection = $true
                continue
            }
            if ($inFailedSection) {
                $m = [regex]::Match($line, '^\s*\d+\s*-\s*([^\s(]+)')
                if ($m.Success) {
                    $testName = $m.Groups[1].Value
                    if (-not $failedTests.Contains($testName)) {
                        $failedTests.Add($testName)
                    }
                }
            }
        }
        if ($failedTests.Count -eq 0) {
            foreach ($line in $captured) {
                $m = [regex]::Match($line, 'Test\s+#\d+:\s+([^\s]+)\s+\.*\*+Failed')
                if ($m.Success) {
                    $testName = $m.Groups[1].Value
                    if (-not $failedTests.Contains($testName)) {
                        $failedTests.Add($testName)
                    }
                }
            }
        }
        foreach ($failedName in $failedTests) {
            $escapedName = [regex]::Escape($failedName)
            Write-Host "Repro: .\dev.ps1 test-fast -Preset $BuildPreset -SkipBuild -Filter '^$escapedName`$'" -ForegroundColor Yellow
        }
        Stop-FastFilesWithExitCode -ExitCode $exitCode -Message "$effectiveLabel failed with exit code $exitCode."
    }
}

function Show-FastFilesHelp {
    @(
        'FastFiles developer entry point (.\dev.ps1 <command> [options])'
        ''
        'Common commands:'
        '  help        Show this command cheat sheet (plain pwsh, no toolchain init)'
        '  doctor      Check VS/MSVC, Windows SDK, CMake, Ninja, CTest, PowerShell 7, and git'
        '  check       Run fast standalone policy & doc-drift gates (markers, diagnostic policy, doc drift)'
        '  build       Configure (if needed) and build [-Preset debug] [-Target <name>] [-Parallel <N>]'
        '  test-fast   Smart focused build + CTest [-Target <name>] [-Filter <regex>] [-SkipBuild] [-Parallel <N>]'
        '  test        Build (unless -SkipBuild) and run CTest [-Preset debug] [-Filter <regex>] [-Parallel <N>]'
        '  test-e2e    Build (unless -SkipBuild) and run desktop UIA E2E [-Preset debug-diagnostic] [-Filter <scenario>]'
        '  test-full   Run CTest + desktop UIA E2E [-Preset debug] [-Filter <regex>] [-SkipBuild] [-Parallel <N>]'
        '  logs        Show diagnostics.log, service.log, and latest build\e2e-artifacts\* log paths'
        '  clean       Stop dev processes and remove build\<preset> [-Preset debug]'
        '  stop        Stop FastFiles development processes under build\'
        ''
        'Examples:'
        '  .\dev.ps1 check'
        '  .\dev.ps1 test-fast -Target ffprotocol_tests'
        '  .\dev.ps1 test-fast -SkipBuild -Filter "^ffdoc_drift_tests$"'
        '  .\dev.ps1 test -SkipBuild -Parallel 8 -Filter "ffprotocol"'
    )
}

function Invoke-FastFilesQuickChecks {
    $shell = Get-FastFilesPowerShell
    if ($null -eq $shell) {
        Stop-FastFilesWithExitCode -ExitCode 3 -Message 'PowerShell was not found.'
    }
    $checks = @(
        [pscustomobject]@{ Name = 'source-markers';    Path = Join-Path $repoRoot 'verify\check_source_markers.ps1' },
        [pscustomobject]@{ Name = 'diagnostic-policy'; Path = Join-Path $repoRoot 'verify\check_diagnostic_policy.ps1' },
        [pscustomobject]@{ Name = 'doc-drift';         Path = Join-Path $repoRoot 'tests\drift\check_doc_drift.ps1' }
    )
    $passed = 0
    $failed = 0
    $firstFailureExit = 0
    foreach ($check in $checks) {
        Write-Host "==> check: $($check.Name)" -ForegroundColor Cyan
        if (-not (Test-Path -LiteralPath $check.Path -PathType Leaf)) {
            Write-Host "FAIL: $($check.Name) (missing script: $($check.Path))" -ForegroundColor Red
            $failed++
            if ($firstFailureExit -eq 0) { $firstFailureExit = 3 }
            continue
        }
        $prevEap = $ErrorActionPreference
        try {
            $ErrorActionPreference = 'Continue'
            & $shell -NoProfile -File $check.Path
            $exitCode = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevEap
        }
        if ($exitCode -eq 0) {
            $passed++
        } else {
            Write-Host "FAIL: $($check.Name) exited with code $exitCode" -ForegroundColor Red
            $failed++
            if ($firstFailureExit -eq 0) { $firstFailureExit = $exitCode }
        }
    }
    $total = $checks.Count
    if ($failed -eq 0) {
        Write-Host "Quick checks summary: PASS ($passed/$total)" -ForegroundColor Green
    } else {
        Write-Host "Quick checks summary: FAIL ($passed/$total passed, $failed failed)" -ForegroundColor Red
        Stop-FastFilesWithExitCode -ExitCode $firstFailureExit -Message "One or more quick checks failed ($failed/$total)."
    }
}

function Get-FastFilesPowerShell {
    $pwsh = Get-Command -Name 'pwsh.exe' -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($null -ne $pwsh) {
        return $pwsh.Path
    }
    $windowsPowerShell = Get-Command -Name 'powershell.exe' -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($null -ne $windowsPowerShell) {
        return $windowsPowerShell.Path
    }
    return $null
}

function Invoke-FastFilesPowerShellScript {
    param(
        [Parameter(Mandatory)] [string] $ScriptPath,
        [Parameter(Mandatory)] [string[]] $Arguments
    )
    $shell = Get-FastFilesPowerShell
    if ($null -eq $shell) {
        throw 'PowerShell was not found. Install PowerShell 7 from https://learn.microsoft.com/powershell/scripting/install/installing-powershell-on-windows.'
    }
    & $shell -NoProfile -File $ScriptPath @Arguments
    $exitCode = $LASTEXITCODE
    if ($exitCode -ne 0) {
        Stop-FastFilesWithExitCode -ExitCode $exitCode -Message "PowerShell helper '$ScriptPath' failed with exit code $exitCode."
    }
}

function Assert-FastFilesBuildTarget {
    param([Parameter(Mandatory)] [string] $BuildPreset)
    $buildRoot = [IO.Path]::GetFullPath((Join-Path $repoRoot 'build'))
    $target = Get-FastFilesBuildDirectory -BuildPreset $BuildPreset
    $rootPrefix = $buildRoot.TrimEnd('\') + '\'
    if (-not $target.StartsWith($rootPrefix, [StringComparison]::OrdinalIgnoreCase) -or
        $target -eq $buildRoot) {
        throw "Refusing to operate outside the generated build tree: '$target'."
    }
    return $target
}

function Show-FastFilesDoctor {
    Write-Host 'FastFiles developer doctor' -ForegroundColor Cyan
    Write-Host "Repository: $repoRoot"
    try {
        $null = Initialize-FastFilesToolchain
    } catch {
        Write-Host 'MSVC: missing' -ForegroundColor Red
        Write-Host 'Windows SDK: unknown' -ForegroundColor Red
        Write-Host 'CMake: missing' -ForegroundColor Red
        Write-Host 'Ninja: missing' -ForegroundColor Red
        Write-Host 'CTest: missing' -ForegroundColor Red
        Write-Host 'Ready: NO' -ForegroundColor Red
        Write-Host "Missing: $($_.Exception.Message)" -ForegroundColor Yellow
        Write-Host 'Suggested fix: Visual Studio Installer -> Desktop development with C++ -> C++ CMake tools for Windows.'
        return $false
    }

    $compiler = Get-Command -Name 'cl.exe' -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    $sdkPath = $env:WindowsSdkDir
    if ([string]::IsNullOrWhiteSpace($sdkPath)) {
        $sdkInclude = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include'
        if (Test-Path -LiteralPath $sdkInclude -PathType Container) {
            $sdkPath = (Get-ChildItem -LiteralPath $sdkInclude -Directory |
                Sort-Object -Property Name -Descending | Select-Object -First 1).FullName
        }
    }
    $pwsh = Get-Command -Name 'pwsh.exe' -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    $compilerPath = if ($null -ne $compiler) { $compiler.Path } else { '' }
    $sdkReady = -not [string]::IsNullOrWhiteSpace($sdkPath) -and (Test-Path -LiteralPath $sdkPath -PathType Container)

    Write-Host "MSVC: $([bool]($null -ne $compiler))$(if ($compilerPath) { " at $compilerPath" })"
    Write-Host "Windows SDK: $sdkReady$(if ($sdkReady) { " at $sdkPath" })"
    Write-Host "CMake: found at $($toolchain.CMakeExe)"
    Write-Host "Ninja: found at $($toolchain.NinjaExe)"
    Write-Host "CTest: found at $($toolchain.CTestExe)"
    if ($null -ne $pwsh) {
        Write-Host "PowerShell 7: found at $($pwsh.Path)"
    } else {
        Write-Host 'PowerShell 7: missing (PowerShell-gated tests will be unavailable)' -ForegroundColor Yellow
    }
    $gitCmd = Get-Command -Name 'git.exe' -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($null -ne $gitCmd) {
        $gitVersion = (& $gitCmd.Path --version 2>$null | Select-Object -First 1)
        $gitVersionText = if ($gitVersion) { " ($(([string]$gitVersion).Trim()))" } else { '' }
        Write-Host "Git: found at $($gitCmd.Path)$gitVersionText"
        $hooksPath = (& $gitCmd.Path -C $repoRoot config --get core.hooksPath 2>$null | Select-Object -First 1)
        $global:LASTEXITCODE = 0
        if (-not [string]::IsNullOrWhiteSpace([string]$hooksPath)) {
            Write-Host "Git core.hooksPath: $(([string]$hooksPath).Trim())"
        } else {
            Write-Host 'Git core.hooksPath: <default (.git/hooks)>'
        }
    } else {
        Write-Host 'Git: missing (informational)' -ForegroundColor Yellow
    }
    Write-Host "Build tree: $(Join-Path $repoRoot 'build')"
    $ready = ($null -ne $compiler) -and $sdkReady
    if ($ready) {
        Write-Host 'Ready: YES' -ForegroundColor Green
    } else {
        Write-Host 'Ready: NO' -ForegroundColor Red
    }
    return $ready
}

function Resolve-NormalizedExecutablePath {
    param([Parameter(Mandatory)] [string] $ExecutablePath)
    $path = $ExecutablePath
    if ($path.StartsWith('\\?\UNC\', [StringComparison]::OrdinalIgnoreCase)) {
        $path = '\\' + $path.Substring(8)
    } elseif ($path.StartsWith('\\?\', [StringComparison]::OrdinalIgnoreCase)) {
        $path = $path.Substring(4)
    }
    return [IO.Path]::GetFullPath($path)
}

function Stop-FastFilesProcessesInRoots {
    param(
        [Parameter(Mandatory)] [string[]] $Roots,
        [switch] $IncludeServiceExe
    )
    $normalizedRoots = @($Roots | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | ForEach-Object {
        ([IO.Path]::GetFullPath($_)).TrimEnd('\') + '\'
    })
    if ($normalizedRoots.Count -eq 0) {
        return
    }
    $filter = if ($IncludeServiceExe) {
        "Name='FastFiles.exe' OR Name='FastFilesEngine.exe' OR Name='FastFilesIndexSvc.exe'"
    } else {
        "Name='FastFiles.exe' OR Name='FastFilesEngine.exe'"
    }
    $processes = @(Get-CimInstance -ClassName Win32_Process -Filter $filter |
        Where-Object {
            if ([string]::IsNullOrWhiteSpace($_.ExecutablePath)) { return $false }
            $full = Resolve-NormalizedExecutablePath -ExecutablePath $_.ExecutablePath
            foreach ($rootPrefix in $normalizedRoots) {
                if ($full.StartsWith($rootPrefix, [StringComparison]::OrdinalIgnoreCase)) {
                    return $true
                }
            }
            return $false
        })
    if ($processes.Count -eq 0) {
        Write-Host 'No matching FastFiles processes are running.'
        return
    }
    foreach ($process in $processes | Sort-Object -Property Name) {
        Write-Host "Stopping $($process.Name) (PID $($process.ProcessId))..."
        Stop-Process -Id ([int]$process.ProcessId) -Force -ErrorAction Stop | Out-Null
        Wait-Process -Id ([int]$process.ProcessId) -Timeout 5 -ErrorAction SilentlyContinue | Out-Null
    }
}

function Stop-FastFilesDevelopmentProcesses {
    $buildRoot = Join-Path $repoRoot 'build'
    Stop-FastFilesProcessesInRoots -Roots @($buildRoot)
}

function Test-IsElevatedAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-LocalWorkstationPaths {
    $localDir = Join-Path $repoRoot '.local'
    $localReleaseDir = Join-Path $repoRoot 'build\local-release'
    return [pscustomobject]@{
        LocalDir        = $localDir
        CerPath         = Join-Path $localDir 'workstation.cer'
        PinPath         = Join-Path $localDir 'workstation-pin.cmake'
        StatePath       = Join-Path $localDir 'workstation-state.json'
        LocalReleaseDir = $localReleaseDir
        UiExe           = Join-Path $localReleaseDir 'src\ui\FastFiles.exe'
        EngineExe       = Join-Path $localReleaseDir 'src\engine\FastFilesEngine.exe'
        ServiceExe      = Join-Path $localReleaseDir 'src\indexsvc\FastFilesIndexSvc.exe'
    }
}

function Get-LocalWorkstationPinThumbprint {
    $paths = Get-LocalWorkstationPaths
    if (-not (Test-Path -LiteralPath $paths.PinPath -PathType Leaf)) {
        throw "Workstation pin file is missing at '$($paths.PinPath)'. Run .\dev.ps1 install-local-service -Elevate first."
    }
    $pinText = Get-Content -LiteralPath $paths.PinPath -Raw
    $engineMatch = [regex]::Match($pinText, 'FASTFILES_ENGINE_SIGNATURE_THUMBPRINT\s+"([0-9A-Fa-f]{40})"')
    $svcMatch = [regex]::Match($pinText, 'FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT\s+"([0-9A-Fa-f]{40})"')
    if (-not $engineMatch.Success -or -not $svcMatch.Success) {
        throw "Workstation pin file '$($paths.PinPath)' does not contain valid 40-hex thumbprints."
    }
    $engineThumb = $engineMatch.Groups[1].Value.ToUpperInvariant()
    $svcThumb = $svcMatch.Groups[1].Value.ToUpperInvariant()
    if ($engineThumb -ne $svcThumb) {
        throw "Workstation pin file '$($paths.PinPath)' has mismatched Engine ($engineThumb) and IndexSvc ($svcThumb) thumbprints."
    }
    if (Test-Path -LiteralPath $paths.CerPath -PathType Leaf) {
        $cerObj = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($paths.CerPath)
        $cerThumb = $cerObj.Thumbprint.ToUpperInvariant()
        if ($cerThumb -ne $engineThumb) {
            throw "Workstation certificate '$($paths.CerPath)' ($cerThumb) does not match pin '$($paths.PinPath)' ($engineThumb)."
        }
    }
    return $engineThumb
}

function Set-LocalWorkstationBinarySignatures {
    param(
        [Parameter(Mandatory)] $Certificate,
        [Parameter(Mandatory)] [string[]] $Paths
    )
    $expectedThumbprint = $Certificate.Thumbprint.ToUpperInvariant()
    foreach ($exePath in $Paths) {
        if (-not (Test-Path -LiteralPath $exePath -PathType Leaf)) {
            throw "Expected binary for signing is missing: '$exePath'."
        }
        # Offline-safe local workstation signing: no external RFC3161 TSA required.
        $sig = Set-AuthenticodeSignature -FilePath $exePath -Certificate $Certificate -HashAlgorithm SHA256
        if ($null -eq $sig -or $null -eq $sig.SignerCertificate -or
            $sig.SignerCertificate.Thumbprint -ine $expectedThumbprint -or
            $sig.Status -in @('HashMismatch', 'NotSigned')) {
            $statusName = if ($null -ne $sig) { $sig.Status } else { 'NullResult' }
            throw "Failed to sign '$exePath' with local workstation certificate ($statusName)."
        }
        Write-Host "Signed (SHA256, offline-safe/untimestamped): $exePath [$expectedThumbprint]" -ForegroundColor Cyan
    }
}

function Ensure-LocalWorkstationSignedBinaries {
    param(
        [Parameter(Mandatory)] [string[]] $Paths,
        [Parameter(Mandatory)] [string] $ExpectedThumbprint
    )
    $needsSign = New-Object 'System.Collections.Generic.List[string]'
    foreach ($exePath in $Paths) {
        if (-not (Test-Path -LiteralPath $exePath -PathType Leaf)) {
            throw "Expected binary is missing: '$exePath'."
        }
        $sig = Get-AuthenticodeSignature -FilePath $exePath
        if ($sig.Status -ne 'Valid' -or $null -eq $sig.SignerCertificate -or
            $sig.SignerCertificate.Thumbprint -ine $ExpectedThumbprint) {
            $needsSign.Add($exePath)
        }
    }
    if ($needsSign.Count -gt 0) {
        $signingCert = Get-ChildItem -LiteralPath "Cert:\CurrentUser\My\$ExpectedThumbprint" -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -eq 'CN=FastFiles Local Workstation' -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date) } |
            Select-Object -First 1
        if ($null -eq $signingCert) {
            throw ("Local workstation signing certificate 'CN=FastFiles Local Workstation' [$ExpectedThumbprint] with private key was not found in Cert:\CurrentUser\My. " +
                   "Run .\dev.ps1 install-local-service -Elevate or .\dev.ps1 install-local -Preset local-release -Build.")
        }
        Set-LocalWorkstationBinarySignatures -Certificate $signingCert -Paths @($needsSign)
    }
    foreach ($exePath in $Paths) {
        $sig = Get-AuthenticodeSignature -FilePath $exePath
        if ($sig.Status -ne 'Valid' -or $null -eq $sig.SignerCertificate -or
            $sig.SignerCertificate.Thumbprint -ine $ExpectedThumbprint) {
            throw ("Signed binary '$exePath' failed Authenticode trust validation (Status=$($sig.Status)). " +
                   "Run .\dev.ps1 install-local-service -Elevate to trust the workstation certificate in LocalMachine stores.")
        }
    }
}

function Invoke-PrepareLocalServiceBuild {
    param(
        [string[]] $Targets = @('FastFiles', 'FastFilesEngine', 'FastFilesIndexSvc'),
        [switch] $ConfigureOnly
    )
    $paths = Get-LocalWorkstationPaths
    if (-not (Test-Path -LiteralPath $paths.LocalDir -PathType Container)) {
        New-Item -ItemType Directory -Path $paths.LocalDir -Force | Out-Null
    }

    $certSubject = 'CN=FastFiles Local Workstation'
    $now = Get-Date
    if ($ForceRegenerateCert) {
        $oldCerts = @(Get-ChildItem -LiteralPath 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -eq $certSubject })
        foreach ($oldCert in $oldCerts) {
            Remove-Item -LiteralPath $oldCert.PSPath -Force -ErrorAction SilentlyContinue | Out-Null
        }
    }

    $cert = Get-ChildItem -LiteralPath 'Cert:\CurrentUser\My' -CodeSigningCert -ErrorAction SilentlyContinue |
        Where-Object { $_.Subject -eq $certSubject -and $_.HasPrivateKey -and $_.NotAfter -gt $now } |
        Sort-Object -Property NotAfter -Descending |
        Select-Object -First 1

    if ($null -eq $cert) {
        Write-Host "Creating self-signed Code Signing certificate '$certSubject' in Cert:\CurrentUser\My..." -ForegroundColor Yellow
        $cert = New-SelfSignedCertificate `
            -Subject $certSubject `
            -Type CodeSigningCert `
            -CertStoreLocation 'Cert:\CurrentUser\My' `
            -KeyExportPolicy NonExportable `
            -KeyAlgorithm RSA `
            -KeyLength 2048 `
            -HashAlgorithm SHA256 `
            -NotAfter $now.AddYears(3)
    } else {
        Write-Host "Reusing existing Code Signing certificate '$certSubject' [$($cert.Thumbprint)]." -ForegroundColor Cyan
    }

    $thumbprint = $cert.Thumbprint.ToUpperInvariant()
    if ($thumbprint -notmatch '^[0-9A-F]{40}$') {
        throw "Unexpected certificate thumbprint format: '$thumbprint'."
    }

    # Export public certificate only (.cer); private key stays in CurrentUser\My.
    Export-Certificate -Cert $cert -FilePath $paths.CerPath -Type CERT -Force | Out-Null

    $pinContent = @(
        "set(FASTFILES_ENGINE_SIGNATURE_THUMBPRINT `"$thumbprint`" CACHE STRING `"`" FORCE)"
        "set(FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT `"$thumbprint`" CACHE STRING `"`" FORCE)"
    ) -join "`n"
    [IO.File]::WriteAllText($paths.PinPath, $pinContent + "`n", [Text.UTF8Encoding]::new($false))

    $null = Initialize-FastFilesToolchain
    $cachePath = Join-Path $paths.LocalReleaseDir 'CMakeCache.txt'
    $needsConfigure = -not (Test-Path -LiteralPath $cachePath -PathType Leaf) -or $ForceRegenerateCert
    if (-not $needsConfigure) {
        $cacheText = Get-Content -LiteralPath $cachePath -Raw
        if ($cacheText -notmatch ("FASTFILES_ENGINE_SIGNATURE_THUMBPRINT:STRING=" + [regex]::Escape($thumbprint)) -or
            $cacheText -notmatch ("FASTFILES_INDEX_SVC_SIGNATURE_THUMBPRINT:STRING=" + [regex]::Escape($thumbprint))) {
            $needsConfigure = $true
        }
    }
    if ($needsConfigure) {
        if (Test-Path -LiteralPath $cachePath -PathType Leaf) {
            Remove-Item -LiteralPath $cachePath -Force | Out-Null
        }
        Write-Host "Configuring 'build\local-release' with pinned thumbprint $thumbprint..." -ForegroundColor Yellow
        Invoke-FastFilesCMake -Arguments @(
            '-S', $repoRoot,
            '-B', $paths.LocalReleaseDir,
            '-G', 'Ninja',
            '-DCMAKE_BUILD_TYPE=Release',
            '-C', $paths.PinPath
        ) | Out-Host
    }

    if ($ConfigureOnly) {
        return [pscustomobject]@{
            Paths      = $paths
            Thumbprint = $thumbprint
        }
    }

    $exeMap = @{
        'FastFiles'         = $paths.UiExe
        'FastFilesEngine'   = $paths.EngineExe
        'FastFilesIndexSvc' = $paths.ServiceExe
    }
    $requestedBinaryPaths = New-Object 'System.Collections.Generic.List[string]'
    foreach ($buildTarget in $Targets) {
        if ($exeMap.ContainsKey($buildTarget)) {
            $requestedBinaryPaths.Add($exeMap[$buildTarget])
        }
    }

    $allBuilt = $requestedBinaryPaths.Count -gt 0
    foreach ($requiredExe in $requestedBinaryPaths) {
        if (-not (Test-Path -LiteralPath $requiredExe -PathType Leaf)) {
            $allBuilt = $false
            break
        }
    }

    if (-not $SkipBuild -or -not $allBuilt) {
        Stop-FastFilesProcessesInRoots -Roots @($paths.LocalReleaseDir) -IncludeServiceExe
        $buildArgs = @('--build', $paths.LocalReleaseDir, '--target') + $Targets
        if ($Parallel -gt 0) {
            $buildArgs += @('--parallel', [string]$Parallel)
        }
        Write-Host "Building 'local-release' ($($Targets -join ', '))..." -ForegroundColor Yellow
        Invoke-FastFilesCMake -Arguments $buildArgs | Out-Host
    }

    if ($requestedBinaryPaths.Count -gt 0) {
        Set-LocalWorkstationBinarySignatures -Certificate $cert -Paths @($requestedBinaryPaths)
    } else {
        $existingBins = @($paths.UiExe, $paths.EngineExe, $paths.ServiceExe | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf })
        if ($existingBins.Count -gt 0) {
            Set-LocalWorkstationBinarySignatures -Certificate $cert -Paths $existingBins
        }
    }
    return [pscustomobject]@{
        Paths      = $paths
        Thumbprint = $thumbprint
    }
}

function Stop-FastFilesUserProgramProcesses {
    $processes = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='FastFiles.exe' OR Name='FastFilesEngine.exe'" |
        Where-Object {
            if ([string]::IsNullOrWhiteSpace($_.ExecutablePath)) { return $false }
            $full = Resolve-NormalizedExecutablePath -ExecutablePath $_.ExecutablePath
            return $full -match '\\AppData\\Local\\Programs\\FastFiles\\(FastFiles|FastFilesEngine)\.exe$'
        })
    foreach ($process in $processes | Sort-Object -Property Name) {
        Write-Host "Stopping $($process.Name) (PID $($process.ProcessId)) at $($process.ExecutablePath)..."
        Stop-Process -Id ([int]$process.ProcessId) -Force -ErrorAction Stop | Out-Null
        Wait-Process -Id ([int]$process.ProcessId) -Timeout 5 -ErrorAction SilentlyContinue | Out-Null
    }
}

function Clear-StaleLocalServiceArtifacts {
    param(
        [Parameter(Mandatory)] [string] $InstallDir,
        [Parameter(Mandatory)] [string] $StagedEngineExe
    )
    $matrixBackup = Join-Path $InstallDir 'FastFilesIndexSvc.exe.matrix-backup'
    if (Test-Path -LiteralPath $matrixBackup) {
        Remove-Item -LiteralPath $matrixBackup -Force | Out-Null
        Write-Host "Removed stale service backup '$matrixBackup'." -ForegroundColor Yellow
    }
    foreach ($extraBackup in @(Get-ChildItem -LiteralPath $InstallDir -Filter '*.matrix-backup' -File -Force -ErrorAction SilentlyContinue)) {
        Remove-Item -LiteralPath $extraBackup.FullName -Force | Out-Null
        Write-Host "Removed stale backup '$($extraBackup.FullName)'." -ForegroundColor Yellow
    }

    if (Get-Command Get-ScheduledTask -ErrorAction SilentlyContinue) {
        $task = Get-ScheduledTask -TaskPath '\FastFiles\' -TaskName 'FastFilesEngine' -ErrorAction SilentlyContinue
        if ($null -ne $task) {
            $installPrefix = ([IO.Path]::GetFullPath($InstallDir)).TrimEnd('\') + '\'
            $execPaths = @($task.Actions | Where-Object { $null -ne $_ -and $_.PSObject.Properties['Execute'] } |
                ForEach-Object { [string]$_.Execute })
            $isStale = $execPaths.Count -eq 0
            foreach ($execPath in $execPaths) {
                $expanded = [Environment]::ExpandEnvironmentVariables($execPath).Trim().Trim('"')
                if ([string]::IsNullOrWhiteSpace($expanded)) {
                    $isStale = $true
                    break
                }
                $resolved = [IO.Path]::GetFullPath($expanded)
                if (-not $resolved.StartsWith($installPrefix, [StringComparison]::OrdinalIgnoreCase) -or
                    -not $resolved.Equals($StagedEngineExe, [StringComparison]::OrdinalIgnoreCase)) {
                    $isStale = $true
                    break
                }
            }
            if ($isStale) {
                $refreshed = $false
                try {
                    $scheduler = New-Object -ComObject 'Schedule.Service'
                    $scheduler.Connect()
                    $folder = $scheduler.GetFolder('\FastFiles')
                    $regTask = $folder.GetTask('FastFilesEngine')
                    $definition = $regTask.Definition
                    if ($definition.Actions.Count -eq 1 -and $definition.Actions.Item(1).Type -eq 0) {
                        $definition.Actions.Item(1).Path = $StagedEngineExe
                        # 6 = TASK_CREATE_OR_UPDATE, 4 = TASK_LOGON_GROUP
                        [void]$folder.RegisterTaskDefinition('FastFilesEngine', $definition, 6, $null, $null, 4)
                        $refreshed = $true
                        Write-Host "Refreshed stale scheduled task \FastFiles\FastFilesEngine -> '$StagedEngineExe'." -ForegroundColor Yellow
                    }
                } catch {
                    $refreshed = $false
                }
                if (-not $refreshed) {
                    Unregister-ScheduledTask -TaskPath '\FastFiles\' -TaskName 'FastFilesEngine' -Confirm:$false -ErrorAction SilentlyContinue | Out-Null
                    Write-Host 'Removed stale scheduled task \FastFiles\FastFilesEngine pointing outside ProgramFiles.' -ForegroundColor Yellow
                }
            }
        }
    }
}

function Invoke-ElevatedLocalServiceInstall {
    param([Parameter(Mandatory)] [string] $TargetUser)
    if (-not (Test-IsElevatedAdministrator)) {
        throw 'Administrator elevation is required for elevated service installation.'
    }
    $paths = Get-LocalWorkstationPaths
    foreach ($required in @($paths.CerPath, $paths.PinPath, $paths.UiExe, $paths.EngineExe, $paths.ServiceExe)) {
        if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
            throw "Required local-release artifact missing: '$required'. Run .\dev.ps1 install-local-service first."
        }
    }

    $cerObj = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($paths.CerPath)
    $thumbprint = $cerObj.Thumbprint.ToUpperInvariant()
    $pinText = Get-Content -LiteralPath $paths.PinPath -Raw
    if ($pinText -notmatch [regex]::Escape($thumbprint)) {
        throw "Workstation pin file '$($paths.PinPath)' does not match certificate thumbprint '$thumbprint'."
    }

    $installDir = Join-Path $env:ProgramFiles 'FastFiles'
    $localAppPrograms = Join-Path $env:LOCALAPPDATA 'Programs\FastFiles'

    $svc = Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue
    if ($null -ne $svc) {
        if ($svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Stopped) {
            Write-Host 'Stopping existing FastFilesIndexSvc service...' -ForegroundColor Yellow
            Stop-Service -Name 'FastFilesIndexSvc' -Force -ErrorAction SilentlyContinue | Out-Null
            try { $svc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(30)) } catch { }
        }
    }
    Stop-FastFilesProcessesInRoots -Roots @((Join-Path $repoRoot 'build'), $localAppPrograms, $installDir) -IncludeServiceExe
    Stop-FastFilesUserProgramProcesses

    $hadRootCert = $null -ne (Get-ChildItem -LiteralPath "Cert:\LocalMachine\Root\$thumbprint" -ErrorAction SilentlyContinue)
    $hadPublisherCert = $null -ne (Get-ChildItem -LiteralPath "Cert:\LocalMachine\TrustedPublisher\$thumbprint" -ErrorAction SilentlyContinue)
    if (-not $hadRootCert) {
        Import-Certificate -FilePath $paths.CerPath -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null
    }
    if (-not $hadPublisherCert) {
        Import-Certificate -FilePath $paths.CerPath -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null
    }

    foreach ($exePath in @($paths.UiExe, $paths.EngineExe, $paths.ServiceExe)) {
        $sig = Get-AuthenticodeSignature -FilePath $exePath
        if ($sig.Status -ne 'Valid' -or $null -eq $sig.SignerCertificate -or
            $sig.SignerCertificate.Thumbprint -ine $thumbprint) {
            throw "Signed binary '$exePath' failed Authenticode trust validation after store import (Status=$($sig.Status))."
        }
    }

    $createdGroup = $false
    $addedUser = $null
    $group = Get-LocalGroup -Name 'FastFilesUsers' -ErrorAction SilentlyContinue
    if ($null -eq $group) {
        New-LocalGroup -Name 'FastFilesUsers' `
            -Description "FastFiles: authorized to reach FastFilesIndexSvc's privileged pipes." | Out-Null
        $createdGroup = $true
    }

    $targetSid = ([System.Security.Principal.NTAccount]$TargetUser).Translate([System.Security.Principal.SecurityIdentifier]).Value
    $existingMembers = @(Get-LocalGroupMember -Group 'FastFilesUsers' -ErrorAction SilentlyContinue)
    $alreadyMember = $false
    foreach ($member in $existingMembers) {
        if ($null -ne $member.SID -and $member.SID.Value -eq $targetSid) {
            $alreadyMember = $true
            break
        }
    }
    if (-not $alreadyMember) {
        Add-LocalGroupMember -Group 'FastFilesUsers' -Member $TargetUser | Out-Null
        $addedUser = $TargetUser
    }

    if (Test-Path -LiteralPath $installDir) {
        $dirItem = Get-Item -LiteralPath $installDir -Force
        if (($dirItem.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing to stage into reparse-point directory '$installDir'."
        }
    } else {
        New-Item -ItemType Directory -Path $installDir -Force | Out-Null
    }

    $stagedSvcExe = Join-Path $installDir 'FastFilesIndexSvc.exe'
    $stagedEngineExe = Join-Path $installDir 'FastFilesEngine.exe'
    Clear-StaleLocalServiceArtifacts -InstallDir $installDir -StagedEngineExe $stagedEngineExe
    Copy-Item -LiteralPath $paths.ServiceExe -Destination $stagedSvcExe -Force | Out-Null
    Copy-Item -LiteralPath $paths.EngineExe -Destination $stagedEngineExe -Force | Out-Null

    # Apply protected ACLs matching src/setup/src/InstallDirAcl.cpp:
    # SYSTEM:F, Administrators:F, FastFilesUsers:RX, Users:RX.
    $acl = [System.Security.AccessControl.DirectorySecurity]::new()
    $acl.SetAccessRuleProtection($true, $false)
    $inherit = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor
               [System.Security.AccessControl.InheritanceFlags]::ObjectInherit
    $prop = [System.Security.AccessControl.PropagationFlags]::None
    $allow = [System.Security.AccessControl.AccessControlType]::Allow
    $systemSid = [System.Security.Principal.SecurityIdentifier]::new([System.Security.Principal.WellKnownSidType]::LocalSystemSid, $null)
    $adminSid = [System.Security.Principal.SecurityIdentifier]::new([System.Security.Principal.WellKnownSidType]::BuiltinAdministratorsSid, $null)
    $usersSid = [System.Security.Principal.SecurityIdentifier]::new([System.Security.Principal.WellKnownSidType]::BuiltinUsersSid, $null)
    $groupSidObj = ([System.Security.Principal.NTAccount]'FastFilesUsers').Translate([System.Security.Principal.SecurityIdentifier])
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($systemSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, $prop, $allow))
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($adminSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, $prop, $allow))
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($groupSidObj, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute, $inherit, $prop, $allow))
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($usersSid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute, $inherit, $prop, $allow))
    Set-Acl -LiteralPath $installDir -AclObject $acl | Out-Null

    foreach ($stagedBin in @($stagedSvcExe, $stagedEngineExe)) {
        $sig = Get-AuthenticodeSignature -FilePath $stagedBin
        if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Thumbprint -ine $thumbprint) {
            throw "Staged binary '$stagedBin' failed Authenticode verification (Status=$($sig.Status))."
        }
    }

    if ($null -ne (Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue)) {
        Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @('delete', 'FastFilesIndexSvc') -Label 'sc.exe delete FastFilesIndexSvc'
        $deadline = [DateTime]::UtcNow.AddSeconds(15)
        while ($null -ne (Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue) -and [DateTime]::UtcNow -lt $deadline) {
            Start-Sleep -Milliseconds 250
        }
    }

    Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @(
        'create', 'FastFilesIndexSvc',
        'binPath=', "`"$stagedSvcExe`"",
        'start=', 'auto',
        'obj=', 'LocalSystem',
        'DisplayName=', 'FastFiles Index Service'
    ) -Label 'sc.exe create FastFilesIndexSvc'

    Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @(
        'failure', 'FastFilesIndexSvc', 'reset=', '86400', 'actions=', 'restart/5000/restart/30000'
    ) -Label 'sc.exe failure FastFilesIndexSvc'

    Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @(
        'failureflag', 'FastFilesIndexSvc', '1'
    ) -Label 'sc.exe failureflag FastFilesIndexSvc'

    # Query-only SCM rights (CC=SERVICE_QUERY_CONFIG, LC=SERVICE_QUERY_STATUS) for FastFilesUsers.
    $sddl = "D:(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLC;;;$($groupSidObj.Value))"
    Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @(
        'sdset', 'FastFilesIndexSvc', $sddl
    ) -Label 'sc.exe sdset FastFilesIndexSvc'

    Start-Service -Name 'FastFilesIndexSvc' | Out-Null
    $startedSvc = Get-Service -Name 'FastFilesIndexSvc' -ErrorAction Stop
    try { $startedSvc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Running, [TimeSpan]::FromSeconds(20)) } catch { }
    $startedSvc.Refresh()
    if ($startedSvc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
        throw "FastFilesIndexSvc failed to reach Running state (status=$($startedSvc.Status))."
    }

    $state = [ordered]@{
        thumbprint               = $thumbprint
        targetUser               = $TargetUser
        createdGroup             = $createdGroup
        addedUser                = $addedUser
        importedRoot             = (-not $hadRootCert)
        importedTrustedPublisher = (-not $hadPublisherCert)
        installDir               = $installDir
        updatedUtc               = [DateTime]::UtcNow.ToString('o')
    }
    $state | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $paths.StatePath -Encoding utf8

    Write-Host "FastFilesIndexSvc is Running from '$stagedSvcExe' (pinned thumbprint $thumbprint)." -ForegroundColor Green
    if ($addedUser) {
        Write-Host "NOTICE: Added '$addedUser' to local group 'FastFilesUsers'." -ForegroundColor Yellow
        Write-Host '        Sign out and sign back in (or reboot) so your Windows logon token includes FastFilesUsers for privileged pipe access.' -ForegroundColor Yellow
    }
}

function Format-ProcessArgument {
    param([Parameter(Mandatory)] [AllowEmptyString()] [string] $Value)
    if ($Value.Length -gt 0 -and $Value -notmatch '[\s"]') {
        return $Value
    }
    $sb = [System.Text.StringBuilder]::new()
    [void]$sb.Append([char]'"')
    $backslashes = 0
    foreach ($ch in $Value.ToCharArray()) {
        if ($ch -eq [char]'\') {
            $backslashes++
        } elseif ($ch -eq [char]'"') {
            [void]$sb.Append([char]'\', $backslashes * 2 + 1)
            [void]$sb.Append([char]'"')
            $backslashes = 0
        } else {
            if ($backslashes -gt 0) {
                [void]$sb.Append([char]'\', $backslashes)
                $backslashes = 0
            }
            [void]$sb.Append($ch)
        }
    }
    if ($backslashes -gt 0) {
        [void]$sb.Append([char]'\', $backslashes * 2)
    }
    [void]$sb.Append([char]'"')
    return $sb.ToString()
}

function Invoke-UninstallLocalService {
    param([string] $TargetUser = '')
    if (-not (Test-IsElevatedAdministrator)) {
        if ($Elevate) {
            $shell = Get-FastFilesPowerShell
            if ($null -eq $shell) {
                throw 'PowerShell was not found for elevated relaunch.'
            }
            $userForChild = if (-not [string]::IsNullOrWhiteSpace($TargetUser)) {
                $TargetUser
            } else {
                [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
            }
            $argList = @(
                '-NoProfile', '-ExecutionPolicy', 'Bypass',
                '-File', (Format-ProcessArgument -Value $PSCommandPath),
                'uninstall-local-service',
                '-CallerUser', (Format-ProcessArgument -Value $userForChild)
            ) -join ' '
            $proc = Start-Process -FilePath $shell -ArgumentList $argList -Verb RunAs -Wait -PassThru
            if ($proc.ExitCode -ne 0) {
                Stop-FastFilesWithExitCode -ExitCode $proc.ExitCode -Message "Elevated uninstall-local-service failed with exit code $($proc.ExitCode)."
            }
            return
        }
        Write-Host 'Elevation is required for uninstall-local-service.' -ForegroundColor Yellow
        Write-Host 'Run either:' -ForegroundColor Yellow
        Write-Host '  .\dev.ps1 uninstall-local-service -Elevate'
        Write-Host 'or from an elevated Administrator PowerShell:'
        Write-Host "  .\dev.ps1 uninstall-local-service -CallerUser `"$([System.Security.Principal.WindowsIdentity]::GetCurrent().Name)`""
        exit 1
    }

    $paths = Get-LocalWorkstationPaths
    $state = $null
    if (Test-Path -LiteralPath $paths.StatePath -PathType Leaf) {
        try { $state = Get-Content -LiteralPath $paths.StatePath -Raw | ConvertFrom-Json } catch { $state = $null }
    }
    $thumbprint = $null
    if ($null -ne $state -and $state.PSObject.Properties['thumbprint'] -and -not [string]::IsNullOrWhiteSpace([string]$state.thumbprint)) {
        $thumbprint = ([string]$state.thumbprint).ToUpperInvariant()
    } elseif (Test-Path -LiteralPath $paths.CerPath -PathType Leaf) {
        try {
            $cerObj = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($paths.CerPath)
            $thumbprint = $cerObj.Thumbprint.ToUpperInvariant()
        } catch { }
    }

    $svc = Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue
    if ($null -ne $svc) {
        if ($svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Stopped) {
            Stop-Service -Name 'FastFilesIndexSvc' -Force -ErrorAction SilentlyContinue | Out-Null
            try { $svc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(30)) } catch { }
        }
        Invoke-FastFilesTool -FilePath 'sc.exe' -Arguments @('delete', 'FastFilesIndexSvc') -Label 'sc.exe delete FastFilesIndexSvc'
        $deadline = [DateTime]::UtcNow.AddSeconds(15)
        while ($null -ne (Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue) -and [DateTime]::UtcNow -lt $deadline) {
            Start-Sleep -Milliseconds 250
        }
        Write-Host 'Removed service FastFilesIndexSvc.'
    }

    $installDir = Join-Path $env:ProgramFiles 'FastFiles'
    $localAppPrograms = Join-Path $env:LOCALAPPDATA 'Programs\FastFiles'
    Stop-FastFilesProcessesInRoots -Roots @((Join-Path $repoRoot 'build'), $localAppPrograms, $installDir) -IncludeServiceExe
    Stop-FastFilesUserProgramProcesses

    if (Get-Command Unregister-ScheduledTask -ErrorAction SilentlyContinue) {
        $task = Get-ScheduledTask -TaskPath '\FastFiles\' -TaskName 'FastFilesEngine' -ErrorAction SilentlyContinue
        if ($null -ne $task) {
            Unregister-ScheduledTask -TaskPath '\FastFiles\' -TaskName 'FastFilesEngine' -Confirm:$false -ErrorAction SilentlyContinue
            Write-Host 'Removed scheduled task \FastFiles\FastFilesEngine.'
        }
    }
    try {
        $scheduler = New-Object -ComObject 'Schedule.Service'
        $scheduler.Connect()
        $rootFolder = $scheduler.GetFolder('\')
        $rootFolder.DeleteFolder('FastFiles', 0)
    } catch { }

    if (Test-Path -LiteralPath $installDir) {
        $item = Get-Item -LiteralPath $installDir -Force
        if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) {
            Remove-Item -LiteralPath $installDir -Recurse -Force
            Write-Host "Removed '$installDir'."
        } else {
            Write-Warning "Skipped removing '$installDir' because it is a reparse point."
        }
    }

    if ($thumbprint) {
        foreach ($storePath in @("Cert:\LocalMachine\Root\$thumbprint", "Cert:\LocalMachine\TrustedPublisher\$thumbprint", "Cert:\CurrentUser\My\$thumbprint")) {
            if (Test-Path -LiteralPath $storePath) {
                Remove-Item -LiteralPath $storePath -Force -ErrorAction SilentlyContinue
                Write-Host "Removed certificate from '$storePath'."
            }
        }
    }

    $group = Get-LocalGroup -Name 'FastFilesUsers' -ErrorAction SilentlyContinue
    if ($null -ne $group) {
        if ($null -ne $state -and $state.PSObject.Properties['addedUser'] -and -not [string]::IsNullOrWhiteSpace([string]$state.addedUser)) {
            Remove-LocalGroupMember -Group 'FastFilesUsers' -Member ([string]$state.addedUser) -ErrorAction SilentlyContinue
        }
        if ($null -ne $state -and $state.PSObject.Properties['createdGroup'] -and [bool]$state.createdGroup) {
            Remove-LocalGroup -Name 'FastFilesUsers' -ErrorAction SilentlyContinue
            Write-Host "Removed local group 'FastFilesUsers'."
        }
    }

    $stagedLocalUi = Join-Path $localAppPrograms 'FastFiles.exe'
    if ($thumbprint -and (Test-Path -LiteralPath $stagedLocalUi -PathType Leaf)) {
        try {
            $uiSig = Get-AuthenticodeSignature -FilePath $stagedLocalUi
            if ($null -ne $uiSig.SignerCertificate -and $uiSig.SignerCertificate.Thumbprint -ieq $thumbprint) {
                Write-Warning "'$stagedLocalUi' was staged from local-release with removed workstation pins. Run '.\dev.ps1 install-local' to refresh degraded-mode binaries."
            }
        } catch { }
    }

    if (Test-Path -LiteralPath $paths.LocalDir) {
        Remove-Item -LiteralPath $paths.LocalDir -Recurse -Force
        Write-Host "Removed '$($paths.LocalDir)'."
    }
    Write-Host 'Local service uninstall completed.' -ForegroundColor Green
}

function Install-LocalAppBinaries {
    param(
        [Parameter(Mandatory)] [string] $SourceUi,
        [Parameter(Mandatory)] [string] $SourceEngine,
        [Parameter(Mandatory)] [string] $Flavor,
        [string] $ExpectedThumbprint = ''
    )

    if (-not (Test-Path -LiteralPath $SourceUi -PathType Leaf)) {
        throw "FastFiles.exe is missing at '$SourceUi'."
    }
    if (-not (Test-Path -LiteralPath $SourceEngine -PathType Leaf)) {
        throw "FastFilesEngine.exe is missing at '$SourceEngine'."
    }

    if (-not [string]::IsNullOrWhiteSpace($ExpectedThumbprint)) {
        Ensure-LocalWorkstationSignedBinaries -Paths @($SourceUi, $SourceEngine) -ExpectedThumbprint $ExpectedThumbprint
    }

    $targetDir = Join-Path $env:LOCALAPPDATA 'Programs\FastFiles'
    Stop-FastFilesProcessesInRoots -Roots @((Join-Path $repoRoot 'build'), $targetDir)

    if (-not (Test-Path -LiteralPath $targetDir -PathType Container)) {
        New-Item -ItemType Directory -Path $targetDir -Force | Out-Null
    }
    $stagedUi = Join-Path $targetDir 'FastFiles.exe'
    $stagedEngine = Join-Path $targetDir 'FastFilesEngine.exe'
    Copy-Item -LiteralPath $SourceUi -Destination $stagedUi -Force | Out-Null
    Copy-Item -LiteralPath $SourceEngine -Destination $stagedEngine -Force | Out-Null

    if (-not [string]::IsNullOrWhiteSpace($ExpectedThumbprint)) {
        foreach ($stagedBin in @($stagedUi, $stagedEngine)) {
            $sig = Get-AuthenticodeSignature -FilePath $stagedBin
            if ($sig.Status -ne 'Valid' -or $null -eq $sig.SignerCertificate -or
                $sig.SignerCertificate.Thumbprint -ine $ExpectedThumbprint) {
                throw "Staged binary '$stagedBin' failed Authenticode verification (Status=$($sig.Status))."
            }
        }
    }

    $programsDir = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs'
    if (-not (Test-Path -LiteralPath $programsDir -PathType Container)) {
        New-Item -ItemType Directory -Path $programsDir -Force | Out-Null
    }
    $shortcutPath = Join-Path $programsDir 'FastFiles.lnk'
    $wsh = New-Object -ComObject WScript.Shell
    try {
        $shortcut = $wsh.CreateShortcut($shortcutPath)
        $shortcut.TargetPath = $stagedUi
        $shortcut.WorkingDirectory = $targetDir
        $shortcut.IconLocation = "$stagedUi,0"
        $shortcut.Description = 'FastFiles'
        $shortcut.Save()
    } finally {
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($wsh)
    }

    $svc = Get-Service -Name 'FastFilesIndexSvc' -ErrorAction SilentlyContinue
    $svcStatus = if ($null -ne $svc) { [string]$svc.Status } else { 'Not installed (degraded mode active)' }

    Write-Host "Installed FastFiles ($Flavor) out-of-tree." -ForegroundColor Green
    Write-Host "  UI:       $stagedUi"
    Write-Host "  Engine:   $stagedEngine"
    Write-Host "  Shortcut: $shortcutPath"
    Write-Host "  Service:  FastFilesIndexSvc = $svcStatus"
}

function Invoke-InstallLocalApp {
    $paths = Get-LocalWorkstationPaths
    $useLocalRelease = $false
    if ($Preset -eq 'release-test') {
        $useLocalRelease = $false
    } elseif ($Preset -eq 'local-release') {
        $useLocalRelease = $true
    } elseif ([string]::IsNullOrWhiteSpace($Preset)) {
        if (Test-Path -LiteralPath $paths.PinPath -PathType Leaf) {
            $useLocalRelease = $true
        }
    } else {
        throw "The install-local workflow supports only 'local-release' or 'release-test'."
    }

    if ($useLocalRelease) {
        $flavor = 'local-release'
        $sourceUi = $paths.UiExe
        $sourceEngine = $paths.EngineExe
        $binariesPresent = (Test-Path -LiteralPath $sourceUi -PathType Leaf) -and
                           (Test-Path -LiteralPath $sourceEngine -PathType Leaf)
        if (($Build -or -not $binariesPresent) -and -not $SkipBuild) {
            $prep = Invoke-PrepareLocalServiceBuild -Targets @('FastFiles', 'FastFilesEngine')
            $expectedThumbprint = $prep.Thumbprint
        } else {
            $expectedThumbprint = Get-LocalWorkstationPinThumbprint
        }
        Install-LocalAppBinaries -SourceUi $sourceUi -SourceEngine $sourceEngine -Flavor $flavor -ExpectedThumbprint $expectedThumbprint
    } else {
        $flavor = 'release-test'
        $buildDirectory = Get-FastFilesBuildDirectory -BuildPreset 'release-test'
        $sourceUi = Join-Path $buildDirectory 'src\ui\FastFiles.exe'
        $sourceEngine = Join-Path $buildDirectory 'src\engine\FastFilesEngine.exe'
        if ($Build -or -not (Test-Path -LiteralPath $sourceUi -PathType Leaf) -or -not (Test-Path -LiteralPath $sourceEngine -PathType Leaf)) {
            if (-not $SkipBuild) {
                $null = Initialize-FastFilesToolchain
                Build-FastFiles -BuildPreset 'release-test' -BuildTarget 'FastFiles'
                Build-FastFiles -BuildPreset 'release-test' -BuildTarget 'FastFilesEngine'
            }
        }
        Install-LocalAppBinaries -SourceUi $sourceUi -SourceEngine $sourceEngine -Flavor $flavor
    }
}

function Deploy-FastFilesLocal {
    if (-not [string]::IsNullOrWhiteSpace($Preset) -and $Preset -notin @('release-test', 'local-release')) {
        throw "The deploy-local workflow supports only 'release-test' or 'local-release'."
    }
    $localPreset = if (-not [string]::IsNullOrWhiteSpace($Preset)) { $Preset } else { 'release-test' }
    if ($localPreset -eq 'local-release') {
        $null = Invoke-PrepareLocalServiceBuild -Targets @('FastFiles', 'FastFilesEngine')
    } else {
        if (-not $SkipBuild) {
            Build-FastFiles -BuildPreset $localPreset -BuildTarget 'FastFiles' | Out-Host
            Build-FastFiles -BuildPreset $localPreset -BuildTarget 'FastFilesEngine' | Out-Host
        }
    }
    Stop-FastFilesDevelopmentProcesses
    $buildDirectory = Assert-FastFilesBuildTarget -BuildPreset $localPreset
    $uiExe = Join-Path $buildDirectory 'src\ui\FastFiles.exe'
    $engineExe = Join-Path $buildDirectory 'src\engine\FastFilesEngine.exe'
    if (-not (Test-Path -LiteralPath $uiExe -PathType Leaf)) {
        throw "FastFiles.exe is missing at '$uiExe'. Run .\dev.ps1 build -Preset $localPreset."
    }
    if (-not (Test-Path -LiteralPath $engineExe -PathType Leaf)) {
        throw "FastFilesEngine.exe is missing at '$engineExe'. Run .\dev.ps1 build -Preset $localPreset."
    }
    $stageDir = Join-Path $buildDirectory 'local-app'
    if (-not (Test-Path -LiteralPath $stageDir -PathType Container)) {
        New-Item -ItemType Directory -Path $stageDir -Force | Out-Null
    }
    $stagedUi = Join-Path $stageDir 'FastFiles.exe'
    $stagedEngine = Join-Path $stageDir 'FastFilesEngine.exe'
    Copy-Item -LiteralPath $uiExe -Destination $stagedUi -Force | Out-Null
    Copy-Item -LiteralPath $engineExe -Destination $stagedEngine -Force | Out-Null
    return $stagedUi
}

function Invoke-FastFilesE2E {
    param(
        [string] $ScenarioFilter = 'all',
        [string] $E2EPreset = ''
    )
    $e2ePreset = if (-not [string]::IsNullOrWhiteSpace($E2EPreset)) {
        $E2EPreset
    } elseif (-not [string]::IsNullOrWhiteSpace($Preset)) {
        $Preset
    } else {
        'debug-diagnostic'
    }
    if (-not $SkipBuild) {
        Build-FastFiles -BuildPreset $e2ePreset
    }
    $e2eScript = Join-Path $repoRoot 'verify/e2e/Run-FastFilesE2E.ps1'
    $e2eExe = Join-Path (Get-FastFilesBuildDirectory -BuildPreset $e2ePreset) 'src/ui/FastFiles.exe'
    $arguments = @('-RepoRoot', $repoRoot, '-Exe', $e2eExe, '-Filter', $ScenarioFilter,
                   '-LifecycleIterations', [string]$LifecycleIterations)
    Invoke-FastFilesPowerShellScript -ScriptPath $e2eScript -Arguments $arguments
}

$script:ExitCode = 0
$pushedLocation = $false
try {
    Push-Location $repoRoot
    $pushedLocation = $true
    $script:PendingExitCode = $null
    $buildPreset = Get-FastFilesBuildPreset

    switch ($Command) {
        'help' {
            Show-FastFilesHelp
        }
        'doctor' {
            if (-not (Show-FastFilesDoctor)) { $script:ExitCode = 1 }
        }
        'check' {
            Invoke-FastFilesQuickChecks
        }
        { $_ -in @('setup', 'bootstrap') } {
            $null = Initialize-FastFilesToolchain
            Write-Host 'Bootstrapping the Debug and disposable diagnostic configure trees...' -ForegroundColor Cyan
            Invoke-FastFilesCMake -Arguments @('--preset', 'debug')
            Invoke-FastFilesCMake -Arguments @('--preset', 'debug-diagnostic')
        }
        'configure' {
            $null = Initialize-FastFilesToolchain
            if ($buildPreset -eq 'local-release') {
                $null = Invoke-PrepareLocalServiceBuild -ConfigureOnly
            } else {
                Invoke-FastFilesCMake -Arguments @('--preset', $buildPreset)
            }
        }
        'build' {
            $null = Initialize-FastFilesToolchain
            Build-FastFiles -BuildPreset $buildPreset -BuildTarget $Target
        }
        'deploy-local' {
            $null = Initialize-FastFilesToolchain
            $deployedPreset = if (-not [string]::IsNullOrWhiteSpace($Preset)) { $Preset } else { 'release-test' }
            $stagedExe = Deploy-FastFilesLocal
            Write-Host "Local $deployedPreset deployment staged." -ForegroundColor Green
            Write-Host "Executable: $stagedExe"
            Write-Host "Launch with: .\dev.ps1 run -Preset $deployedPreset"
        }
        'install-local' {
            Invoke-InstallLocalApp
        }
        'install-local-service' {
            $currentIdentityName = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
            $targetUser = if (-not [string]::IsNullOrWhiteSpace($CallerUser)) {
                $CallerUser
            } else {
                $currentIdentityName
            }
            $prep = $null
            if (-not $SkipPrep) {
                $prep = Invoke-PrepareLocalServiceBuild
            }
            if (Test-IsElevatedAdministrator) {
                Invoke-ElevatedLocalServiceInstall -TargetUser $targetUser
                if (-not $SkipPrep -and $null -ne $prep -and $targetUser -ieq $currentIdentityName) {
                    Install-LocalAppBinaries -SourceUi $prep.Paths.UiExe -SourceEngine $prep.Paths.EngineExe `
                        -Flavor 'local-release' -ExpectedThumbprint $prep.Thumbprint
                } elseif (-not $SkipPrep -and $targetUser -ine $currentIdentityName) {
                    Write-Host "Note: Run '.\dev.ps1 install-local -Preset local-release' in '$targetUser''s non-elevated session to stage %LOCALAPPDATA%\Programs\FastFiles." -ForegroundColor Yellow
                }
            } elseif ($Elevate) {
                $callerLocalPrograms = Join-Path $env:LOCALAPPDATA 'Programs\FastFiles'
                Stop-FastFilesProcessesInRoots -Roots @((Join-Path $repoRoot 'build'), $callerLocalPrograms)
                $shell = Get-FastFilesPowerShell
                if ($null -eq $shell) {
                    throw 'PowerShell was not found for elevated relaunch.'
                }
                $argList = @(
                    '-NoProfile', '-ExecutionPolicy', 'Bypass',
                    '-File', (Format-ProcessArgument -Value $PSCommandPath),
                    'install-local-service',
                    '-CallerUser', (Format-ProcessArgument -Value $targetUser),
                    '-SkipPrep'
                ) -join ' '
                $proc = Start-Process -FilePath $shell -ArgumentList $argList -Verb RunAs -Wait -PassThru
                if ($proc.ExitCode -ne 0) {
                    Stop-FastFilesWithExitCode -ExitCode $proc.ExitCode -Message "Elevated install-local-service failed with exit code $($proc.ExitCode)."
                }
                $paths = if ($null -ne $prep) { $prep.Paths } else { Get-LocalWorkstationPaths }
                $expectedThumbprint = if ($null -ne $prep) { $prep.Thumbprint } else { Get-LocalWorkstationPinThumbprint }
                Install-LocalAppBinaries -SourceUi $paths.UiExe -SourceEngine $paths.EngineExe `
                    -Flavor 'local-release' -ExpectedThumbprint $expectedThumbprint
                Write-Host 'Local service installation completed.' -ForegroundColor Green
                if (Test-Path -LiteralPath $paths.StatePath -PathType Leaf) {
                    try {
                        $state = Get-Content -LiteralPath $paths.StatePath -Raw | ConvertFrom-Json
                        if ($state.PSObject.Properties['addedUser'] -and -not [string]::IsNullOrWhiteSpace([string]$state.addedUser)) {
                            Write-Host "NOTICE: Added '$($state.addedUser)' to local group 'FastFilesUsers'." -ForegroundColor Yellow
                            Write-Host '        Sign out and sign back in (or reboot) so your Windows logon token includes FastFilesUsers for privileged pipe access.' -ForegroundColor Yellow
                        }
                    } catch { }
                }
            } else {
                Write-Host "User-scope preparation complete: .local\workstation.cer, .local\workstation-pin.cmake, and signed build\local-release binaries are ready." -ForegroundColor Green
                Write-Host "Elevation is required to import the certificate into LocalMachine stores, stage into '$env:ProgramFiles\FastFiles', create 'FastFilesUsers', and register 'FastFilesIndexSvc'." -ForegroundColor Yellow
                Write-Host 'Run either:' -ForegroundColor Yellow
                Write-Host '  .\dev.ps1 install-local-service -Elevate'
                Write-Host 'or from an elevated Administrator PowerShell:'
                Write-Host "  .\dev.ps1 install-local-service -CallerUser `"$targetUser`""
                exit 1
            }
        }
        'uninstall-local-service' {
            Invoke-UninstallLocalService -TargetUser $CallerUser
        }
        'verify-live-service' {
            $scriptPath = Join-Path $repoRoot 'verify/check_live_privileged_service.ps1'
            if (-not (Test-Path -LiteralPath $scriptPath -PathType Leaf)) {
                throw "Live privileged service verification script is missing: '$scriptPath'."
            }
            Invoke-FastFilesPowerShellScript -ScriptPath $scriptPath -Arguments @('-RepoRoot', $repoRoot)
        }
        'run' {
            $null = Initialize-FastFilesToolchain
            if ($buildPreset -eq 'release-test') {
                $executable = Deploy-FastFilesLocal
            } else {
                if (-not $SkipBuild) {
                    Build-FastFiles -BuildPreset $buildPreset
                }
                $executable = Join-Path (Get-FastFilesBuildDirectory -BuildPreset $buildPreset) 'src/ui/FastFiles.exe'
                if (-not (Test-Path -LiteralPath $executable -PathType Leaf)) {
                    throw "FastFiles.exe is missing at '$executable'. Run .\dev.ps1 build -Preset $buildPreset."
                }
            }
            $workingDirectory = [IO.Path]::GetDirectoryName($executable)
            if ($Gallery) {
                $started = Start-Process -FilePath $executable -WorkingDirectory $workingDirectory -ArgumentList '--gallery' -PassThru
            } else {
                $started = Start-Process -FilePath $executable -WorkingDirectory $workingDirectory -PassThru
            }
            Write-Host "FastFiles started (PID $($started.Id))." -ForegroundColor Green
            Write-Host "Executable: $executable"
            Write-Host 'Use .\dev.ps1 stop when the manual run is complete.'
        }
        'test' {
            $null = Initialize-FastFilesToolchain
            if (-not $SkipBuild) {
                Build-FastFiles -BuildPreset $buildPreset
            }
            Invoke-FastFilesCTest -BuildPreset $buildPreset -TestFilter $Filter
        }
        'test-full' {
            $null = Initialize-FastFilesToolchain
            if (-not $SkipBuild) {
                Build-FastFiles -BuildPreset $buildPreset
            }
            Invoke-FastFilesCTest -BuildPreset $buildPreset -TestFilter $Filter
            $e2eFilter = if ($Filter) { $Filter } else { 'all' }
            $e2ePreset = if (-not [string]::IsNullOrWhiteSpace($Preset)) { $Preset } else { 'debug-diagnostic' }
            Invoke-FastFilesE2E -ScenarioFilter $e2eFilter -E2EPreset $e2ePreset
        }
        'test-e2e' {
            $null = Initialize-FastFilesToolchain
            $e2eFilter = if ($Filter) { $Filter } else { 'all' }
            Invoke-FastFilesE2E -ScenarioFilter $e2eFilter -E2EPreset $buildPreset
        }
        'test-fast' {
            $null = Initialize-FastFilesToolchain
            $testDirectory = Get-FastFilesBuildDirectory -BuildPreset $buildPreset
            if (-not [string]::IsNullOrWhiteSpace($Target)) {
                $testFilter = if (-not [string]::IsNullOrWhiteSpace($Filter)) {
                    $Filter
                } else {
                    '^' + [regex]::Escape($Target) + '$'
                }
                if (-not $SkipBuild) {
                    Build-FastFiles -BuildPreset $buildPreset -BuildTarget $Target
                }
                Invoke-FastFilesCTest -BuildPreset $buildPreset -TestFilter $testFilter -Label "Focused CTest '$testFilter'"
            } elseif (-not [string]::IsNullOrWhiteSpace($Filter)) {
                if (-not $SkipBuild) {
                    $availableTargets = Get-FastFilesBuildTargets -BuildPreset $buildPreset
                    if ($availableTargets.Contains($Filter)) {
                        Build-FastFiles -BuildPreset $buildPreset -BuildTarget $Filter
                    } else {
                        $matchedTests = @(Get-FastFilesMatchingCTestNames -TestDirectory $testDirectory -TestFilter $Filter)
                        if ($matchedTests.Count -gt 0) {
                            $nonPsTests = @($matchedTests | Where-Object { -not (Test-IsCTestOnlyPowerShellTest -TestName $_) })
                            if ($nonPsTests.Count -eq 0) {
                                Write-Host "Skipping C++ build: all $($matchedTests.Count) matching CTest test(s) for '$Filter' are CTest-only PowerShell tests." -ForegroundColor Cyan
                            } else {
                                $matchedTargets = @($nonPsTests | Where-Object { $availableTargets.Contains($_) })
                                if ($matchedTargets.Count -eq $nonPsTests.Count) {
                                    Build-FastFiles -BuildPreset $buildPreset -BuildTarget $matchedTargets
                                } else {
                                    Write-Host "Some matching CTest tests for '$Filter' are not direct Ninja targets; building the '$buildPreset' preset..." -ForegroundColor Yellow
                                    Build-FastFiles -BuildPreset $buildPreset
                                }
                            }
                        } else {
                            Write-Host "No CTest tests match filter '$Filter' in '$testDirectory'; skipping build so CTest reports discovery failure." -ForegroundColor Yellow
                        }
                    }
                }
                Invoke-FastFilesCTest -BuildPreset $buildPreset -TestFilter $Filter -Label "Focused CTest '$Filter'"
            } else {
                $defaultTarget = 'ffpreview_tests'
                if (-not $SkipBuild) {
                    Build-FastFiles -BuildPreset $buildPreset -BuildTarget $defaultTarget
                }
                Invoke-FastFilesCTest -BuildPreset $buildPreset -TestFilter '^ffpreview_tests$' -Label "Focused CTest '^ffpreview_tests$'"
            }
        }
        'clean' {
            $buildDirectory = Assert-FastFilesBuildTarget -BuildPreset $buildPreset
            Stop-FastFilesDevelopmentProcesses
            if (Test-Path -LiteralPath $buildDirectory) {
                Remove-Item -LiteralPath $buildDirectory -Recurse -Force
                Write-Host "Removed generated build tree: $buildDirectory"
            } else {
                Write-Host "Build tree does not exist: $buildDirectory"
            }
        }
        'rebuild' {
            $null = Initialize-FastFilesToolchain
            $buildDirectory = Assert-FastFilesBuildTarget -BuildPreset $buildPreset
            if (Test-Path -LiteralPath $buildDirectory) {
                Remove-Item -LiteralPath $buildDirectory -Recurse -Force
            }
            Build-FastFiles -BuildPreset $buildPreset -BuildTarget $Target
        }
        'package' {
            $null = Initialize-FastFilesToolchain
            if ($buildPreset -ne 'release-test') {
                throw "The package command is reserved for the unsigned 'release-test' preset. Use .\dev.ps1 build -Preset $buildPreset for another build."
            }
            Build-FastFiles -BuildPreset $buildPreset
            Write-Host 'Development package build complete. This is the unsigned release-test artifact, not a production installer.' -ForegroundColor Green
            Write-Host "FastFiles.exe: $(Join-Path (Get-FastFilesBuildDirectory -BuildPreset $buildPreset) 'src/ui/FastFiles.exe')"
        }
        'logs' {
            $logPath = Join-Path (Join-Path $env:LOCALAPPDATA 'FastFiles') 'logs\diagnostics.log'
            Write-Host "Diagnostics: $logPath"
            if (Test-Path -LiteralPath $logPath -PathType Leaf) {
                Get-Content -LiteralPath $logPath -Tail 80
            } else {
                Write-Host 'No diagnostic log has been created yet.'
            }

            $serviceLogPath = Join-Path $env:ProgramData 'FastFiles\Logs\service.log'
            Write-Host ''
            Write-Host "Service log: $serviceLogPath"
            try {
                if (Test-Path -LiteralPath $serviceLogPath -PathType Leaf -ErrorAction Stop) {
                    Get-Content -LiteralPath $serviceLogPath -Tail 40 -ErrorAction Stop
                } else {
                    Write-Host 'No service log found.'
                }
            } catch [System.UnauthorizedAccessException] {
                Write-Host 'Service log path is access-restricted from an unprivileged shell (read from an elevated shell if needed).' -ForegroundColor Yellow
            } catch {
                if ($_.Exception.Message -match 'Access.*denied') {
                    Write-Host 'Service log path is access-restricted from an unprivileged shell (read from an elevated shell if needed).' -ForegroundColor Yellow
                } else {
                    Write-Host "Service log could not be read: $($_.Exception.Message)" -ForegroundColor Yellow
                }
            }

            $e2eArtifactsRoot = Join-Path $repoRoot 'build\e2e-artifacts'
            Write-Host ''
            Write-Host "E2E artifacts: $e2eArtifactsRoot"
            if (Test-Path -LiteralPath $e2eArtifactsRoot -PathType Container) {
                $latestRun = Get-ChildItem -LiteralPath $e2eArtifactsRoot -Directory -ErrorAction SilentlyContinue |
                    Sort-Object -Property LastWriteTimeUtc -Descending |
                    Select-Object -First 1
                if ($null -ne $latestRun) {
                    Write-Host "Latest E2E run: $($latestRun.FullName)"
                    $artifactLogs = @(Get-ChildItem -LiteralPath $latestRun.FullName -Recurse -File -ErrorAction SilentlyContinue |
                        Where-Object { $_.Name -match '(summary|fail|error|diagnostic|log|report)' } |
                        Sort-Object -Property FullName |
                        Select-Object -First 10)
                    if ($artifactLogs.Count -gt 0) {
                        foreach ($artifactLog in $artifactLogs) {
                            Write-Host "  - $($artifactLog.FullName)"
                        }
                    } else {
                        Write-Host '  No summary or failure log files found in latest E2E artifact directory.'
                    }
                } else {
                    Write-Host 'No E2E artifact runs found.'
                }
            } else {
                Write-Host 'No E2E artifacts directory exists yet.'
            }
        }
        'stop' {
            Stop-FastFilesDevelopmentProcesses
        }
        'dogfood' {
            $null = Initialize-FastFilesToolchain
            if (-not $SkipBuild) {
                Build-FastFiles -BuildPreset 'debug-diagnostic'
            }
            $fixtureRoot = Join-Path ([IO.Path]::GetTempPath()) 'FastFiles-dogfood'
            $fixtureScript = Join-Path $repoRoot 'verify/dogfood/New-DogfoodFixture.ps1'
            $fixtureArguments = @('-Root', $fixtureRoot, '-Profile', 'Small')
            if ($ResetFixture) { $fixtureArguments += '-Reset' }
            Invoke-FastFilesPowerShellScript -ScriptPath $fixtureScript -Arguments $fixtureArguments
            $executable = Join-Path (Get-FastFilesBuildDirectory -BuildPreset 'debug-diagnostic') 'src/ui/FastFiles.exe'
            $workingDirectory = [IO.Path]::GetDirectoryName($executable)
            $started = Start-Process -FilePath $executable -WorkingDirectory $workingDirectory -PassThru
            Write-Host "FastFiles dogfood session started (PID $($started.Id))." -ForegroundColor Green
            Write-Host "Fixture: $fixtureRoot"
            Write-Host 'Walk through Home, browse, nested navigation, Back/Forward/Up, Search, Storage Analysis, preview, settings, resize, tabs, close/reopen, then run .\dev.ps1 stop.'
        }
        'fixture' {
            $fixtureRoot = Join-Path ([IO.Path]::GetTempPath()) 'FastFiles-dogfood'
            $fixtureScript = Join-Path $repoRoot 'verify/dogfood/New-DogfoodFixture.ps1'
            $arguments = @('-Root', $fixtureRoot, '-Profile', 'Small')
            if ($ResetFixture) { $arguments += '-Reset' }
            Invoke-FastFilesPowerShellScript -ScriptPath $fixtureScript -Arguments $arguments
            Write-Host "Safe fixture: $fixtureRoot" -ForegroundColor Green
            Write-Host 'Open it in FastFiles with Ctrl+L; it is outside the repository and marked for safe cleanup.'
        }
        'fixture-clean' {
            $fixtureRoot = Join-Path ([IO.Path]::GetTempPath()) 'FastFiles-dogfood'
            $fixtureScript = Join-Path $repoRoot 'verify/dogfood/Reset-DogfoodFixture.ps1'
            Invoke-FastFilesPowerShellScript -ScriptPath $fixtureScript -Arguments @('-Root', $fixtureRoot)
        }
    }
} catch {
    $script:ExitCode = if ($null -ne $script:PendingExitCode -and $script:PendingExitCode -ne 0) {
        $script:PendingExitCode
    } else {
        1
    }
    $script:PendingExitCode = $null
    Write-Error $_.Exception.Message -ErrorAction Continue
} finally {
    if ($pushedLocation) {
        Pop-Location
    }
}
exit $script:ExitCode
