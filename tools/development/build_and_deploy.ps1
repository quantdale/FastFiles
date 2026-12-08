# FastFiles build, test, and (opt-in) commit/push compatibility script.
# Run this from the FastFiles repo root in Visual Studio Developer PowerShell.
# Git mutation is never performed by default. To commit and push, pass
# -Commit together with -CommitMessage (required when -Commit is used).
# Examples:
#   ./tools/development/build_and_deploy.ps1                   # build + test only
#   ./tools/development/build_and_deploy.ps1 -SkipTests        # build only
#   ./tools/development/build_and_deploy.ps1 -Commit -CommitMessage "fix: ..." # build + test + commit + push

param(
    [switch]$SkipBuild,
    [switch]$SkipTests,
    [switch]$Commit,
    [string]$CommitMessage = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
Push-Location $repoRoot
try {

Write-Host "=== FastFiles Build & Deploy Script ===" -ForegroundColor Cyan

# Verify we're in the right directory
if (-not (Test-Path (Join-Path $repoRoot 'CMakeLists.txt'))) {
    Write-Error "CMakeLists.txt not found. Please run this script from the FastFiles repo root."
}

# Step 1: Configure
if (-not $SkipBuild) {
    Write-Host "`n[1/4] Configuring with cmake --preset debug..." -ForegroundColor Yellow
    cmake --preset debug
    if ($LASTEXITCODE -ne 0) {
        Write-Error "CMake configuration failed."
    }
    Write-Host "Configuration successful." -ForegroundColor Green
} else {
    Write-Host "`n[1/4] Skipping build (--SkipBuild)" -ForegroundColor DarkGray
}

# Step 2: Build
if (-not $SkipBuild) {
    Write-Host "`n[2/4] Building with cmake --build --preset debug..." -ForegroundColor Yellow
    cmake --build --preset debug
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Build failed."
    }
    Write-Host "Build successful." -ForegroundColor Green
} else {
    Write-Host "`n[2/4] Skipping build (--SkipBuild)" -ForegroundColor DarkGray
}

# Step 3: Test
if (-not $SkipTests) {
    Write-Host "`n[3/4] Running tests with ctest --preset debug..." -ForegroundColor Yellow
    ctest --preset debug --output-on-failure
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Tests failed (exit $LASTEXITCODE). Aborting."
    } else {
        Write-Host "All tests passed." -ForegroundColor Green
    }
} else {
    Write-Host "`n[3/4] Skipping tests (--SkipTests)" -ForegroundColor DarkGray
}

# Step 4: Commit and push (opt-in; never runs unless -Commit is passed)
if ($Commit) {
    if (-not $CommitMessage) {
        Write-Error "A commit message is required: pass -CommitMessage when using -Commit."
    }

    Write-Host "`n[4/4] Committing and pushing..." -ForegroundColor Yellow

    Import-Module (Join-Path $repoRoot 'verify\core\Governance.psm1') -Force -DisableNameChecking
    $govCommit = Assert-AgentGovernance -Operation 'git-commit' -RepoRoot $repoRoot -PassThru
    if (-not $govCommit.ok) {
        Write-Error "governance refused commit: $($govCommit.message)"
    }

    # Require explicit pre-staged changes; never blindly run `git add -A`.
    git diff --cached --quiet
    if ($LASTEXITCODE -eq 0) {
        Write-Error "No staged changes to commit. Stage the intended files with 'git add <files>' before passing -Commit."
    }

    Write-Host "`nStaged changes to commit:" -ForegroundColor Cyan
    git diff --cached --stat | ForEach-Object { Write-Host "  $_" }

    git commit -m $CommitMessage
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Git commit failed."
    }

    $govPush = Assert-AgentGovernance -Operation 'git-push' -RepoRoot $repoRoot -PassThru
    if (-not $govPush.ok) {
        Write-Error "governance refused push: $($govPush.message)"
    }
    git push
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Git push failed."
    }
    
    Write-Host "Commit and push successful." -ForegroundColor Green
} else {
    Write-Host "`n[4/4] Skipping commit/push (not requested; pass -Commit to enable)" -ForegroundColor DarkGray
}

Write-Host "`n=== Done ===" -ForegroundColor Cyan
} finally {
    Pop-Location
}
