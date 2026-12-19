<#
    Phase 5 Gate 3 Extended Visual Proof for FastFiles.

    Captures live DWM extended-frame-bounds PNGs (via VisualCapture.psm1 +
    UiaDriver.psm1; PrintWindow is never used, CurrentUser\Root is never
    mutated) across the full Gate 3 matrix:
      - Home (Light, Dark, Follow-System)
      - Browse (standard, empty, long names / Unicode / emoji, deep >260 path)
      - Multi-tab + overflow & Dual-Pane (left active, right active)
      - Search (collapsed, expanded filters, live results, zero results)
      - Preview pane (supported text/code + unsupported binary) & Details open/closed
      - Command Palette, Settings (scrolled), Storage Analysis (list + treemap)
      - Narrow (600px) and Wide (1400px) window geometries

    Usage:
      pwsh ./verify/visual/Invoke-Gate3VisualProof.ps1
      pwsh ./verify/visual/Invoke-Gate3VisualProof.ps1 -Exe build\release-test\local-app\FastFiles.exe -OutputRoot build\visual-artifacts\gate3
#>
[CmdletBinding()]
param(
    [string] $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path,
    [string] $Exe = 'build\debug-diagnostic\src\ui\FastFiles.exe',
    [string] $OutputRoot = 'build\visual-artifacts\gate3'
)

Set-StrictMode -Version 3.0
$ErrorActionPreference = 'Stop'

$repo = [IO.Path]::GetFullPath($RepoRoot)
$exePath = if ([IO.Path]::IsPathRooted($Exe)) { $Exe } else { Join-Path $repo $Exe }
if (-not (Test-Path -LiteralPath $exePath -PathType Leaf)) {
    throw "GATE3_VISUAL_EXE_MISSING: $exePath"
}
$outPath = if ([IO.Path]::IsPathRooted($OutputRoot)) { $OutputRoot } else { Join-Path $repo $OutputRoot }

Import-Module (Join-Path $repo 'verify\uia-driver\UiaDriver.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $repo 'verify\capabilities\windows-ui-automation-validation\UiAutomationValidation.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $repo 'verify\capabilities\windows-ui-automation-validation\UiAutomationWin32.psm1') -Force -Global -DisableNameChecking
Import-Module (Join-Path $repo 'verify\visual\VisualCapture.psm1') -Force -DisableNameChecking

$gate3ScenarioIds = @(
    'gate3-home-light',
    'gate3-home-dark',
    'gate3-home-follow-system',
    'gate3-browse-standard',
    'gate3-browse-empty',
    'gate3-browse-long-unicode',
    'gate3-browse-deep-path',
    'gate3-multitab-overflow',
    'gate3-dual-pane-left',
    'gate3-dual-pane-right',
    'gate3-search-collapsed',
    'gate3-search-expanded',
    'gate3-search-live-results',
    'gate3-search-zero-results',
    'gate3-preview-supported',
    'gate3-preview-unsupported',
    'gate3-details-closed',
    'gate3-command-palette',
    'gate3-settings-scrolled',
    'gate3-storage-list',
    'gate3-storage-treemap',
    'gate3-geometry-narrow-600',
    'gate3-geometry-wide-1400'
)

if (-not ('FfGate3WindowPos' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class FfGate3WindowPos
{
    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool SetWindowPos(IntPtr hWnd, IntPtr insertAfter, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll", EntryPoint = "SendMessageW")]
    public static extern IntPtr SendMessage(IntPtr hwnd, uint message, IntPtr wParam, IntPtr lParam);
    public const uint SWP_NOZORDER = 0x0004;
    public const uint SWP_SHOWWINDOW = 0x0040;
    public const uint CB_SETCURSEL = 0x014E;
    public const uint TCM_SETCURFOCUS = 0x1330;
    public const uint WM_VSCROLL = 0x0115;
    public const int SB_PAGEDOWN = 3;
}
'@
}

function Write-Gate3Log {
    param([string] $Message)
    Write-Host "[gate3-visual] $Message"
}

function Set-Gate3WindowSize {
    param($Main, [int] $X, [int] $Y, [int] $Width, [int] $Height)
    $hwnd = [IntPtr]$Main.Current.NativeWindowHandle
    if ($hwnd -eq [IntPtr]::Zero) { throw 'main window has no HWND' }
    $flags = [FfGate3WindowPos]::SWP_NOZORDER -bor [FfGate3WindowPos]::SWP_SHOWWINDOW
    if (-not [FfGate3WindowPos]::SetWindowPos($hwnd, [IntPtr]::Zero, $X, $Y, $Width, $Height, $flags)) {
        throw "SetWindowPos failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    }
}

function Set-Gate3Theme {
    param($Driver, $Main, [int] $ProcessId, [ValidateSet('Light', 'Dark', 'FollowSystem')][string] $Theme)
    $null = Invoke-UiaOpenSettings -Driver $Driver -Main $Main -ProcessId $ProcessId
    $settings = $null
    $deadline = [DateTime]::UtcNow.AddSeconds(10)
    while (-not $settings -and [DateTime]::UtcNow -lt $deadline) {
        try { $settings = Find-UiaElement -Driver $Driver -ClassName 'FastFilesSettingsDialog' -ProcessId $ProcessId -TimeoutMs 1000 } catch { $settings = $null }
    }
    if (-not $settings) { throw 'settings dialog did not appear while selecting theme' }
    $combos = @(Find-UiaElement -Driver $Driver -ClassName 'ComboBox' -FromElement $settings -TimeoutMs 2000 -All)
    if ($combos.Count -lt 1) { throw 'settings theme combo was not discoverable' }
    $index = switch ($Theme) { 'Light' { 0 } 'Dark' { 1 } 'FollowSystem' { 2 } }
    $comboHwnd = [IntPtr]$combos[0].Current.NativeWindowHandle
    $sel = if ($comboHwnd -ne [IntPtr]::Zero) {
        [FfGate3WindowPos]::SendMessage($comboHwnd, [FfGate3WindowPos]::CB_SETCURSEL, [IntPtr]$index, [IntPtr]::Zero).ToInt64()
    } else { -1 }
    if ($comboHwnd -eq [IntPtr]::Zero -or $sel -lt 0) {
        throw "could not select $Theme in settings theme combo"
    }
    $ok = Find-UiaElement -Driver $Driver -AutomationId '1' -FromElement $settings -TimeoutMs 1500
    if (-not $ok) { throw 'settings OK button was not discoverable' }
    $null = Invoke-UiaElementAction -Driver $Driver -Element $ok
    $closed = Wait-UiaElementGone -Driver $Driver -ClassName 'FastFilesSettingsDialog' -ProcessId $ProcessId -TimeoutMs 3000 -PollIntervalMs 200
    if (-not $closed) { throw "settings dialog did not close after selecting $Theme" }
    $null = Set-UiaForeground -Driver $Driver -Element $Main
    Start-Sleep -Milliseconds 450
}

function Get-Gate3MeanBrightness {
    param([Parameter(Mandatory)][string] $Path)
    Add-Type -AssemblyName System.Drawing
    $bmp = [System.Drawing.Bitmap]::new($Path)
    try {
        $sum = 0.0
        $count = 0
        for ($y = 0; $y -lt $bmp.Height; $y += 16) {
            for ($x = 0; $x -lt $bmp.Width; $x += 16) {
                $px = $bmp.GetPixel($x, $y)
                $sum += (0.299 * $px.R + 0.587 * $px.G + 0.114 * $px.B)
                $count++
            }
        }
        if ($count -eq 0) { return 0.0 }
        return ($sum / $count)
    } finally { $bmp.Dispose() }
}

function Get-Gate3Redactions {
    param($Driver, $Main)
    try {
        $pal = Find-UiaElement -Driver $Driver -AutomationId '6301' -FromElement $Main -TimeoutMs 150
        if ($null -ne $pal) { return @() }
    } catch { }
    $rects = [System.Collections.Generic.List[object]]::new()
    $seen = @{}
    $addRedaction = {
        param($Element)
        try {
            $br = Get-UiaElementProperty -Driver $Driver -Element $Element -Name 'BoundingRectangle'
            if ($br -and $br.width -gt 0 -and $br.height -gt 0) {
                $key = "$($br.x),$($br.y),$($br.width),$($br.height)"
                if (-not $seen.ContainsKey($key)) {
                    $seen[$key] = $true
                    [void]$rects.Add($br)
                }
            }
        } catch { }
    }
    foreach ($pattern in @('*:\*', '\\*\*')) {
        foreach ($ct in @('Edit', 'Text')) {
            try {
                foreach ($el in @(Find-UiaElement -Driver $Driver -ControlType $ct -NameLike $pattern -FromElement $Main -TimeoutMs 800 -All)) {
                    & $addRedaction $el
                }
            } catch { }
        }
    }
    try {
        $chrome = Find-UiaElement -Driver $Driver -ClassName 'FastFilesNavigationChrome' -FromElement $Main -TimeoutMs 300
        if ($chrome) {
            foreach ($child in @(Get-UiaChildren -Driver $Driver -Element $chrome)) {
                $id = Get-UiaElementIdentity -Driver $Driver -Element $child
                if ($id.ControlType -eq 'Edit' -or $id.ClassName -eq 'Edit') {
                    $val = ''
                    try { $val = [string](Get-UiaElementTextValue -Driver $Driver -Element $child) } catch { }
                    if ($val -like '*:\*' -or $val -like '\\*\*') {
                        & $addRedaction $child
                    }
                }
            }
        }
    } catch { }
    try {
        foreach ($item in @(Find-UiaElement -Driver $Driver -ControlType 'ListItem' -FromElement $Main -TimeoutMs 600 -All)) {
            $id = Get-UiaElementIdentity -Driver $Driver -Element $item
            if ([string]$id.AutomationId -like 'Pane.*.Home.*') {
                $helpText = ''
                try { $helpText = [string](Get-UiaElementProperty -Driver $Driver -Element $item -Name 'HelpText') } catch { }
                if ($helpText -like '*:\*' -or $helpText -like '\\*\*') {
                    & $addRedaction $item
                }
            }
        }
    } catch { }
    return @($rects.ToArray())
}

function Invoke-Gate3Capture {
    param(
        $Run, $Driver, $Main, [int] $ProcessId,
        [string] $ScenarioId, [string] $ExpectedState, [string] $Theme, [int] $Width,
        [string] $PaneMode, $Assertion, $CaptureElement = $null,
        [string] $ExpectedDuplicateOf = '',
        [string] $IntentionalDuplicateReason = '',
        [double] $MaxMeanBrightness = -1.0
    )
    $element = if ($CaptureElement) { $CaptureElement } else { $Main }
    if ($PaneMode -eq 'dialog') {
        try { $null = Set-UiaForeground -Driver $Driver -Element $element } catch { }
    } else {
        Invoke-UiaActivateAppWindow -Driver $Driver -Main $Main
        if (-not (Test-UiaForegroundWindow -Driver $Driver -Element $Main)) {
            $null = Add-VisualScenarioResult -Run $Run -ScenarioId $ScenarioId -ExpectedState $ExpectedState `
                -FixtureId 'gate3' -Theme $Theme -Width $Width -PaneMode $PaneMode -DpiScale 100 `
                -Status 'FAIL' -Reason 'FastFiles was not foreground at capture time' -AssertionPass $false `
                -AssertionEvidence $Assertion
            return $null
        }
    }
    $null = Wait-UiaStableGeometry -Driver $Driver -Element $element -TimeoutMs 4000
    $privacy = if ($PaneMode -eq 'dialog') { @() } else { Get-Gate3Redactions -Driver $Driver -Main $Main }
    if (-not $Assertion.Pass) {
        $null = Add-VisualScenarioResult -Run $Run -ScenarioId $ScenarioId -ExpectedState $ExpectedState `
            -FixtureId 'gate3' -Theme $Theme -Width $Width -PaneMode $PaneMode -DpiScale 100 `
            -Status 'FAIL' -Reason ($Assertion | ConvertTo-Json -Compress) -AssertionPass $false `
            -AssertionEvidence $Assertion
        return $null
    }
    try {
        $capParams = @{
            Run = $Run
            Element = $element
            ScenarioId = $ScenarioId
            AssertionPass = $true
            PrivacyTheme = $Theme
            PrivacyRectangles = $privacy
        }
        if (-not [string]::IsNullOrWhiteSpace($ExpectedDuplicateOf) -and
            -not [string]::IsNullOrWhiteSpace($IntentionalDuplicateReason)) {
            $capParams['ExpectedDuplicateOf'] = $ExpectedDuplicateOf
            $capParams['IntentionalDuplicateReason'] = $IntentionalDuplicateReason
        }
        $shot = Capture-VisualWindow @capParams
        $observedDpi = if ($shot.Bounds -and $shot.Bounds.Dpi) { [int]$shot.Bounds.Dpi } else { 0 }
        if ($observedDpi -le 0) { throw 'GATE3_DPI_UNOBSERVED' }
        $meanBrightness = Get-Gate3MeanBrightness -Path $shot.Path
        if ($MaxMeanBrightness -gt 0.0 -and $meanBrightness -ge $MaxMeanBrightness) {
            throw "theme brightness check failed for '$ScenarioId': observed mean=$meanBrightness expected < $MaxMeanBrightness"
        }
        $observedPercent = [int][Math]::Round($observedDpi * 100.0 / 96.0)
        $null = Add-VisualScenarioResult -Run $Run -ScenarioId $ScenarioId -ExpectedState $ExpectedState `
            -FixtureId 'gate3' -Theme $Theme -Width $Width -PaneMode $PaneMode `
            -DpiScalePercent $observedPercent -ObservedDpi $observedDpi `
            -Status 'PASS' -AssertionPass $true -AssertionEvidence $Assertion `
            -ScreenshotPath $shot.Path -ImageHash $shot.Hash -PrivacyRedactions $shot.PrivacyRedactions
        Write-Gate3Log "PASS $ScenarioId -> $($shot.Path)"
        return [pscustomobject]@{ Path = $shot.Path; Bounds = $shot.Bounds; MeanBrightness = $meanBrightness }
    } catch {
        $null = Add-VisualScenarioResult -Run $Run -ScenarioId $ScenarioId -ExpectedState $ExpectedState `
            -FixtureId 'gate3' -Theme $Theme -Width $Width -PaneMode $PaneMode -DpiScale 100 `
            -Status 'FAIL' -Reason $_.Exception.Message -AssertionPass $false `
            -AssertionEvidence $Assertion
        Write-Gate3Log "FAIL $ScenarioId -> $($_.Exception.Message)"
        return $null
    }
}

function Select-TerminalRowByName {
    param($Driver, $Main, [string] $TargetName)
    $group = Find-UiaElement -Driver $Driver -AutomationId 'ColumnView' -FromElement $Main -TimeoutMs 4000
    $pane0 = Wait-UiaDirectChild -Driver $Driver -Parent $group -AutomationId 'Pane.0' -TimeoutMs 3000
    $lists = @(Get-UiaChildren -Driver $Driver -Element $pane0 | Where-Object {
        (Get-UiaElementIdentity -Driver $Driver -Element $_).ControlType -eq 'List' })
    if ($lists.Count -eq 0) { return $false }
    $terminal = $lists[$lists.Count - 1]
    $items = @(Find-UiaElement -Driver $Driver -ControlType 'ListItem' -FromElement $terminal -TimeoutMs 3000 -All)
    foreach ($item in $items) {
        $name = [string](Get-UiaElementProperty -Driver $Driver -Element $item -Name 'Name')
        if ($name -eq $TargetName) {
            try { Invoke-UiaPattern -Driver $Driver -Element $item -PatternName 'ScrollItem' -Method 'ScrollIntoView' } catch { }
            try { Invoke-UiaPattern -Driver $Driver -Element $item -PatternName 'SelectionItem' -Method 'Select' } catch { }
            $pt = Get-UiaClickablePoint -Driver $Driver -Element $item
            if ($pt) {
                $null = Send-UiaMouseInput -Driver $Driver -X $pt.x -Y $pt.y -Button 'Left' -Action 'Click'
            }
            return $true
        }
    }
    return $false
}

function Test-Gate3HomeVisible {
    param($Driver, $Main, [int] $ProcessId = 0)
    try {
        $homeEl = Find-UiaElement -Driver $Driver -AutomationId 'Pane.0.Home' -FromElement $Main -TimeoutMs 2500
        if ($null -ne $homeEl) { return $true }
    } catch { }
    if ($ProcessId -gt 0) {
        try {
            $homeEl = Find-UiaElement -Driver $Driver -AutomationId 'Pane.0.Home' -ProcessId $ProcessId -TimeoutMs 1500
            if ($null -ne $homeEl) { return $true }
        } catch { }
    }
    try {
        $tabEl = Find-UiaElement -Driver $Driver -Name '1: Home' -FromElement $Main -TimeoutMs 1000
        return ($null -ne $tabEl)
    } catch { return $false }
}

function Set-Gate3ActivePane {
    param($Driver, $Main, [string] $PaneId)
    $pane = $null
    $columnView = $null
    try {
        $columnView = Find-UiaElement -Driver $Driver -AutomationId 'ColumnView' -FromElement $Main -TimeoutMs 3000
    } catch { }
    if ($columnView) {
        $deadline = [DateTime]::UtcNow.AddMilliseconds(3000)
        while ($null -eq $pane -and [DateTime]::UtcNow -lt $deadline) {
            foreach ($child in @(Get-UiaChildren -Driver $Driver -Element $columnView)) {
                $id = Get-UiaElementIdentity -Driver $Driver -Element $child
                if ($id -and $id.AutomationId -eq $PaneId) {
                    $pane = $child
                    break
                }
            }
            if ($null -eq $pane) {
                Start-Sleep -Milliseconds 100
            }
        }
    } else {
        $pane = Find-UiaElement -Driver $Driver -AutomationId $PaneId -FromElement $Main -TimeoutMs 3000
    }
    if (-not $pane) { return [pscustomobject]@{ Pass = $false; Detail = "$PaneId not found" } }
    try { $pane.SetFocus() } catch { }
    $br = Get-UiaElementProperty -Driver $Driver -Element $pane -Name 'BoundingRectangle'
    if ($br -and $br.width -gt 0 -and $br.height -gt 0) {
        $cx = [int]($br.x + [Math]::Min(120, [Math]::Max(20, [int]($br.width / 3))))
        $cy = [int]($br.y + [Math]::Min(120, [Math]::Max(20, [int]($br.height / 2))))
        $null = Send-UiaMouseInput -Driver $Driver -X $cx -Y $cy -Button 'Left' -Action 'Click'
        Start-Sleep -Milliseconds 200
    }
    return [pscustomobject]@{ Pass = $true }
}

$avail = Get-UiaDriverAvailability
if (-not $avail.Available) {
    Write-Gate3Log "GATE3_VISUAL_SKIPPED: $($avail.Reason)"
    exit 2
}

New-Item -ItemType Directory -Path $outPath -Force | Out-Null
$appSha = (Get-FileHash -LiteralPath $exePath -Algorithm SHA256).Hash.ToLowerInvariant()
$run = New-VisualCaptureRun -Root $outPath -ApplicationSha $appSha
$log = { param($m) Write-Gate3Log $m }
$ctx = $null
$deepRoot = $null
$exit = 1

try {
    $ctx = New-UiaScenarioContext -Exe $exePath -RepoRoot $repo -ScenarioId 'gate3-visual' -LogFn $log
    if (-not $ctx -or -not $ctx.Main) { throw 'main window did not appear' }
    $driver = $ctx.Driver
    $main = $ctx.Main
    $appPid = [int]$ctx.Launched.Id

    Invoke-UiaActivateAppWindow -Driver $driver -Main $main
    $null = Keep-UiaWindowTopmost -Driver $driver -Element $main -Topmost $true
    Set-Gate3WindowSize -Main $main -X 60 -Y 40 -Width 1280 -Height 800
    $null = Set-UiaForeground -Driver $driver -Element $main
    $null = Wait-UiaStableGeometry -Driver $driver -Element $main -TimeoutMs 5000
    $columnViewReady = $false
    for ($i = 0; $i -lt 20 -and -not $columnViewReady; $i++) {
        try {
            $null = Find-UiaElement -Driver $driver -AutomationId 'ColumnView' -FromElement $main -TimeoutMs 500
            $columnViewReady = $true
        } catch {
            Start-Sleep -Milliseconds 250
        }
    }

    # Prepare disposable fixtures inside $ctx.FixtureRoot
    $stdFolder = Join-Path $ctx.FixtureRoot 'StandardBrowse'
    $emptyFolder = Join-Path $ctx.FixtureRoot 'EmptyBrowse'
    $uniFolder = Join-Path $ctx.FixtureRoot 'UnicodeBrowse'
    New-Item -ItemType Directory -Path $stdFolder, $emptyFolder, $uniFolder, (Join-Path $stdFolder 'Subfolder') -Force | Out-Null

    Set-Content -LiteralPath (Join-Path $stdFolder 'alpha_notes.txt') -Value "FastFiles Gate 3 Preview Line 1`nLine 2: C++20 Direct2D" -Encoding utf8
    Set-Content -LiteralPath (Join-Path $stdFolder 'config.json') -Value '{"gate":3,"status":"ready"}' -Encoding utf8
    [IO.File]::WriteAllBytes((Join-Path $stdFolder 'binary_blob.bin'), [byte[]]@(0x00, 0xFF, 0xFE, 0x01, 0x7F, 0x80, 0x90, 0x00))

    Set-Content -LiteralPath (Join-Path $uniFolder 'Documentation_日本語.txt') -Value '日本語テスト' -Encoding utf8
    Set-Content -LiteralPath (Join-Path $uniFolder 'تقرير_عربي_2026.pdf') -Value 'RTL test' -Encoding utf8
    Set-Content -LiteralPath (Join-Path $uniFolder 'Emoji_✨_Report_🚀.log') -Value 'emoji' -Encoding utf8
    Set-Content -LiteralPath (Join-Path $uniFolder 'VeryLongFileName_Direct2D_Ellipsis_And_Column_Truncation_Verification_2026.json') -Value '{}' -Encoding utf8

    # Deep >260-char path fixture
    $deepRoot = Join-Path $ctx.FixtureRoot 'DeepRoot'
    $deepCurrent = $deepRoot
    for ($seg = 1; $seg -le 12; $seg++) {
        $deepCurrent = Join-Path $deepCurrent ("SubDirectorySegment_${seg}_0123456789ABCDEF")
    }
    $deepExtended = "\\?\$deepCurrent"
    $null = [IO.Directory]::CreateDirectory($deepExtended)
    [IO.File]::WriteAllText((Join-Path $deepExtended 'deep_item_260plus.txt'), 'deep path ok')

    # 1-3. Home: Light, Dark, Follow-System
    Set-Gate3Theme -Driver $driver -Main $main -ProcessId $appPid -Theme 'Light'
    $homeCmd = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'home' `
        -ExpectedNames @('Home') -ExpectedCommandName 'Home' -ExpectedCommandId 'navigation.home'
    $homeVis = Test-Gate3HomeVisible -Driver $driver -Main $main -ProcessId $appPid
    $sidebarLight = $null
    try { $sidebarLight = Find-UiaElement -Driver $driver -AutomationId 'NavigationSidebar' -FromElement $main -TimeoutMs 1500 } catch { }
    $lightCap = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-home-light' -ExpectedState 'Home in Light theme' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$homeCmd.Pass -and [bool]$homeVis -and ($null -ne $sidebarLight); Cmd = $homeCmd.Detail; HomeVisible = $homeVis })

    Set-Gate3Theme -Driver $driver -Main $main -ProcessId $appPid -Theme 'Dark'
    $homeDarkVis = Test-Gate3HomeVisible -Driver $driver -Main $main -ProcessId $appPid
    $sidebarDark = $null
    try { $sidebarDark = Find-UiaElement -Driver $driver -AutomationId 'NavigationSidebar' -FromElement $main -TimeoutMs 1500 } catch { }
    $darkCapParams = @{
        Run = $run; Driver = $driver; Main = $main; ProcessId = $appPid
        ScenarioId = 'gate3-home-dark'; ExpectedState = 'Home in Dark theme'
        Theme = 'Dark'; Width = 1280; PaneMode = 'single'
        Assertion = ([pscustomobject]@{ Pass = [bool]$homeDarkVis -and ($null -ne $sidebarDark); HomeVisible = $homeDarkVis })
    }
    if ($lightCap -and $lightCap.MeanBrightness -gt 0.0) {
        $darkCapParams['MaxMeanBrightness'] = ($lightCap.MeanBrightness - 10.0)
    }
    $null = Invoke-Gate3Capture @darkCapParams

    Set-Gate3Theme -Driver $driver -Main $main -ProcessId $appPid -Theme 'FollowSystem'
    $appsUseLight = 1
    try {
        $pers = Get-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -Name 'AppsUseLightTheme' -ErrorAction Stop
        $appsUseLight = [int]$pers.AppsUseLightTheme
    } catch { }
    $followResolvedTheme = if ($appsUseLight -eq 0) { 'Dark' } else { 'Light' }
    $followExpectedDup = if ($appsUseLight -eq 0) { 'gate3-home-dark' } else { 'gate3-home-light' }
    $homeFollowVis = Test-Gate3HomeVisible -Driver $driver -Main $main -ProcessId $appPid
    $sidebarFollow = $null
    try { $sidebarFollow = Find-UiaElement -Driver $driver -AutomationId 'NavigationSidebar' -FromElement $main -TimeoutMs 1500 } catch { }
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-home-follow-system' -ExpectedState 'Home in Follow-System theme' `
        -Theme $followResolvedTheme -Width 1280 -PaneMode 'single' `
        -ExpectedDuplicateOf $followExpectedDup `
        -IntentionalDuplicateReason 'FollowSystem resolves to the active host OS theme' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$homeFollowVis -and ($null -ne $sidebarFollow); HomeVisible = $homeFollowVis; HostAppsUseLight = $appsUseLight })

    Set-Gate3Theme -Driver $driver -Main $main -ProcessId $appPid -Theme 'Light'

    # 4-7. Browse: standard, empty, long/Unicode/emoji, deep >260
    $navStd = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $stdFolder -ExpectedLeaf 'StandardBrowse'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-browse-standard' -ExpectedState 'Standard folder browse' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$navStd.Pass; Detail = $navStd.Detail })

    # 15-17. Preview supported, Preview unsupported, Details closed (while in StandardBrowse)
    $selTxt = Select-TerminalRowByName -Driver $driver -Main $main -TargetName 'alpha_notes.txt'
    $readyOk = Wait-UiaCondition -Driver $driver -TimeoutMs 6000 -PollIntervalMs 200 -Description 'Preview Ready' -ScriptBlock {
        ([string](Get-UiaElementProperty -Driver $driver -Element $main -Name 'HelpText')) -eq 'Preview: Ready'
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-preview-supported' -ExpectedState 'Details & supported text preview (Preview: Ready)' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$selTxt -and [bool]$readyOk })

    $selBin = Select-TerminalRowByName -Driver $driver -Main $main -TargetName 'binary_blob.bin'
    $unsupOk = Wait-UiaCondition -Driver $driver -TimeoutMs 6000 -PollIntervalMs 200 -Description 'Preview Unsupported' -ScriptBlock {
        ([string](Get-UiaElementProperty -Driver $driver -Element $main -Name 'HelpText')) -eq 'Preview: Unsupported'
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-preview-unsupported' -ExpectedState 'Details & unsupported binary preview (Preview: Unsupported)' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$selBin -and [bool]$unsupOk })

    $detOff = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'toggle details' `
        -ExpectedNames @() -ExpectedCommandName 'Toggle Details Pane' -ExpectedCommandId 'view.toggle-details-pane'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-details-closed' -ExpectedState 'Column View with Details pane closed' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$detOff.Pass })
    $null = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'toggle details' `
        -ExpectedNames @() -ExpectedCommandName 'Toggle Details Pane' -ExpectedCommandId 'view.toggle-details-pane'

    $navEmpty = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $emptyFolder -ExpectedLeaf 'EmptyBrowse'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-browse-empty' -ExpectedState 'Empty folder browse' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$navEmpty.Pass; Detail = $navEmpty.Detail })

    $navUni = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $uniFolder -ExpectedLeaf 'UnicodeBrowse'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-browse-long-unicode' -ExpectedState 'Long filenames, Unicode, and emoji browse' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$navUni.Pass; Detail = $navUni.Detail })

    $deepLeaf = Split-Path $deepCurrent -Leaf
    $navDeep = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $deepCurrent -ExpectedLeaf $deepLeaf
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-browse-deep-path' -ExpectedState "Deep >260-char path ($($deepCurrent.Length) chars)" `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$navDeep.Pass -and ($deepCurrent.Length -gt 260); Detail = "len=$($deepCurrent.Length); $($navDeep.Detail)" })

    # 8. Multi-tab + overflow
    $null = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $stdFolder -ExpectedLeaf 'StandardBrowse'
    for ($t = 0; $t -lt 10; $t++) {
        $null = Send-UiaInput -Driver $driver -Keys '{CTRL}t'
        Start-Sleep -Milliseconds 120
    }
    $overflowBtn = $null
    $overflowVisible = Wait-UiaCondition -Driver $driver -TimeoutMs 5000 -PollIntervalMs 200 -Description 'Tab overflow button visible' -ScriptBlock {
        try {
            $script:overflowBtn = Find-UiaElement -Driver $driver -AutomationId '8208' -FromElement $main -TimeoutMs 400
            if (-not $script:overflowBtn) { return $false }
            $off = Get-UiaElementProperty -Driver $driver -Element $script:overflowBtn -Name 'IsOffscreen'
            $br = Get-UiaElementProperty -Driver $driver -Element $script:overflowBtn -Name 'BoundingRectangle'
            return (-not [bool]$off) -and $br -and $br.width -gt 0
        } catch { return $false }
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-multitab-overflow' -ExpectedState 'Multi-tab strip with overflow button visible' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$overflowVisible })
    for ($t = 0; $t -lt 10; $t++) {
        $null = Send-UiaInput -Driver $driver -Keys '{CTRL}w'
        Start-Sleep -Milliseconds 80
    }

    # 9-10. Dual-Pane left active & right active
    $null = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $stdFolder -ExpectedLeaf 'StandardBrowse'
    $dualOn = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'dual pane' `
        -ExpectedNames @() -ExpectedCommandName 'Toggle Dual Pane' -ExpectedCommandId 'navigation.toggle-dual-pane'
    $leftAct = Set-Gate3ActivePane -Driver $driver -Main $main -PaneId 'Pane.0'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-dual-pane-left' -ExpectedState 'Dual-Pane with left pane (Pane.0) active' `
        -Theme 'Light' -Width 1280 -PaneMode 'dual' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$dualOn.Pass -and [bool]$leftAct.Pass })

    $rightAct = Set-Gate3ActivePane -Driver $driver -Main $main -PaneId 'Pane.1'
    $rightNav = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $uniFolder -ExpectedLeaf 'UnicodeBrowse'
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-dual-pane-right' -ExpectedState 'Dual-Pane with right pane (Pane.1) active' `
        -Theme 'Light' -Width 1280 -PaneMode 'dual' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$rightAct.Pass -and [bool]$rightNav.Pass; NavDetail = $rightNav.Detail })
    $null = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'dual pane' `
        -ExpectedNames @() -ExpectedCommandName 'Toggle Dual Pane' -ExpectedCommandId 'navigation.toggle-dual-pane'

    # 11-14. Search: collapsed, expanded, live results, zero results
    $searchCmd = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'search' `
        -ExpectedNames @('Filters') -ExpectedCommandName 'Search' -ExpectedCommandId 'search.focus'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-search-collapsed' -ExpectedState 'Fast Search with Filters collapsed' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$searchCmd.Pass })

    $filtersBtn = Find-UiaElement -Driver $driver -AutomationId 'Search.Filters' -FromElement $main -TimeoutMs 2000
    if ((Invoke-UiaPattern -Driver $driver -Element $filtersBtn -PatternName 'ExpandCollapse' -Method 'GetState') -eq 'Collapsed') {
        $null = Invoke-UiaPattern -Driver $driver -Element $filtersBtn -PatternName 'ExpandCollapse' -Method 'Expand'
        Start-Sleep -Milliseconds 300
    }
    $expState = Invoke-UiaPattern -Driver $driver -Element $filtersBtn -PatternName 'ExpandCollapse' -Method 'GetState'
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-search-expanded' -ExpectedState 'Fast Search with Filters expanded' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = ($expState -eq 'Expanded') })

    $qLive = Set-UiaSearchQuery -Driver $driver -Main $main -ProcessId $appPid -Query 'alpha_notes'
    $liveReady = Wait-UiaCondition -Driver $driver -TimeoutMs 10000 -PollIntervalMs 200 -Description 'alpha_notes search hit' -ScriptBlock {
        $names = @(Get-UiaSearchResultItems -Driver $driver -Main $main -ProcessId $appPid -TimeoutMs 600 |
            ForEach-Object { Get-UiaElementProperty -Driver $driver -Element $_ -Name 'Name' })
        return $names -contains 'alpha_notes.txt'
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-search-live-results' -ExpectedState 'Fast Search live results' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$qLive.Pass -and [bool]$liveReady })

    $sentinel = 'zzzz_gate3_zero_results_sentinel_999'
    $qZero = Set-UiaSearchQuery -Driver $driver -Main $main -ProcessId $appPid -Query $sentinel
    $zeroReady = Wait-UiaCondition -Driver $driver -TimeoutMs 8000 -PollIntervalMs 200 -Description 'zero results' -ScriptBlock {
        $s = Get-UiaSearchQuerySurface -Driver $driver -Main $main -ProcessId $appPid
        return ([string]$s.queryText -eq $sentinel) -and (@($s.resultNames).Count -eq 0)
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-search-zero-results' -ExpectedState 'Fast Search zero results' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$qZero.Pass -and [bool]$zeroReady })
    $null = Close-UiaSearchPanelIfOpen -Driver $driver -Main $main -ProcessId $appPid

    # 18. Command Palette
    Invoke-UiaActivateAppWindow -Driver $driver -Main $main
    $null = Send-UiaInput -Driver $driver -Keys '{CTRL}{SHIFT}p'
    Start-Sleep -Milliseconds 600
    $palEdit = $null
    try { $palEdit = Find-UiaElement -Driver $driver -AutomationId '6301' -FromElement $main -TimeoutMs 2500 } catch { }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-command-palette' -ExpectedState 'Command Palette visible over shell' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = ($null -ne $palEdit) })
    $null = Send-UiaInput -Driver $driver -Keys '{ESC}'
    Start-Sleep -Milliseconds 300

    # 19. Settings (scrolled on Shortcuts page)
    $null = Invoke-UiaOpenSettings -Driver $driver -Main $main -ProcessId $appPid
    $settingsEl = Find-UiaElement -Driver $driver -ClassName 'FastFilesSettingsDialog' -ProcessId $appPid -TimeoutMs 4000
    $null = Set-UiaForeground -Driver $driver -Element $settingsEl
    $shortcutsTab = $null
    try { $shortcutsTab = Find-UiaElement -Driver $driver -Name 'Shortcuts' -FromElement $settingsEl -TimeoutMs 2000 } catch { }
    if ($shortcutsTab) {
        try { $null = Invoke-UiaPattern -Driver $driver -Element $shortcutsTab -PatternName 'SelectionItem' -Method 'Select' } catch { }
    }
    $shortcutsActive = $false
    try { $shortcutsActive = ($null -ne (Find-UiaElement -Driver $driver -AutomationId '40001' -FromElement $settingsEl -TimeoutMs 600)) } catch { }
    if (-not $shortcutsActive) {
        $tabCtrl = Find-UiaElement -Driver $driver -ClassName 'SysTabControl32' -FromElement $settingsEl -TimeoutMs 2000
        try { $tabCtrl.SetFocus() } catch { }
        for ($tabStep = 0; $tabStep -lt 6 -and -not $shortcutsActive; $tabStep++) {
            $null = Send-UiaInput -Driver $driver -Keys '{RIGHT}'
            Start-Sleep -Milliseconds 150
            try { $shortcutsActive = ($null -ne (Find-UiaElement -Driver $driver -AutomationId '40001' -FromElement $settingsEl -TimeoutMs 400)) } catch { }
        }
    }
    Start-Sleep -Milliseconds 350
    $lv = Find-UiaElement -Driver $driver -ClassName 'SysListView32' -FromElement $settingsEl -TimeoutMs 2000
    $lvHwnd = [IntPtr]$lv.Current.NativeWindowHandle
    if ($lvHwnd -ne [IntPtr]::Zero) {
        $null = [FfGate3WindowPos]::SendMessage($lvHwnd, [FfGate3WindowPos]::WM_VSCROLL, [IntPtr][FfGate3WindowPos]::SB_PAGEDOWN, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 250
    }
    Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-settings-scrolled' -ExpectedState 'Settings dialog on Shortcuts page scrolled down' `
        -Theme 'Light' -Width 620 -PaneMode 'dialog' -CaptureElement $settingsEl `
        -Assertion ([pscustomobject]@{ Pass = ($null -ne $settingsEl -and $shortcutsActive -and $lvHwnd -ne [IntPtr]::Zero) })
    $null = Invoke-UiaCloseSettingsDialog -Driver $driver -Main $main -ProcessId $appPid
    $null = Set-UiaForeground -Driver $driver -Element $main

    # 20-21. Storage Analysis (list + treemap)
    $null = Invoke-UiaAddressBarNavigate -Driver $driver -Main $main -ProcessId $appPid -Path $stdFolder -ExpectedLeaf 'StandardBrowse'
    $storCmd = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'analyze' `
        -ExpectedNames @('Overview') -ExpectedCommandName 'Analyze Storage' -ExpectedCommandId 'storage.analyze'
    $drillRadio = Find-UiaElement -Driver $driver -Name 'Drill Down' -FromElement $main -TimeoutMs 3000
    $null = Invoke-UiaPattern -Driver $driver -Element $drillRadio -PatternName 'SelectionItem' -Method 'Select'
    $storListReady = Wait-UiaCondition -Driver $driver -TimeoutMs 10000 -PollIntervalMs 200 -Description 'Storage Drill Down ListItem rows' -ScriptBlock {
        try {
            $row = Find-UiaElement -Driver $driver -ControlType 'ListItem' -FromElement $main -TimeoutMs 400
            return ($null -ne $row)
        } catch { return $false }
    }
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-storage-list' -ExpectedState 'Storage Analysis Drill Down list view' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = [bool]$storCmd.Pass -and ($null -ne $drillRadio) -and [bool]$storListReady })

    $treemapRadio = Find-UiaElement -Driver $driver -Name 'Treemap' -FromElement $main -TimeoutMs 3000
    $null = Invoke-UiaPattern -Driver $driver -Element $treemapRadio -PatternName 'SelectionItem' -Method 'Select'
    $treemapReady = Wait-UiaCondition -Driver $driver -TimeoutMs 10000 -PollIntervalMs 200 -Description 'Storage.Treemap tiles' -ScriptBlock {
        try {
            $tm = Find-UiaElement -Driver $driver -AutomationId 'Storage.Treemap' -FromElement $main -TimeoutMs 400
            if (-not $tm) { return $false }
            return (@(Get-UiaChildren -Driver $driver -Element $tm).Count -gt 0)
        } catch { return $false }
    }
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-storage-treemap' -ExpectedState 'Storage Analysis Treemap view' `
        -Theme 'Light' -Width 1280 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = ($null -ne $treemapRadio) -and [bool]$treemapReady })

    # 22-23. Narrow (600px) & Wide (1400px) window geometries
    $null = Invoke-UiaPaletteCommand -Driver $driver -Main $main -ProcessId $appPid -Query 'home' `
        -ExpectedNames @('Home') -ExpectedCommandName 'Home' -ExpectedCommandId 'navigation.home'

    Set-Gate3WindowSize -Main $main -X 60 -Y 40 -Width 600 -Height 720
    $null = Wait-UiaStableGeometry -Driver $driver -Element $main -TimeoutMs 4000
    $narrowBounds = Get-VisualWindowBounds -Element $main
    $narrowSidebar = $null
    $narrowSidebarLogical = -1.0
    try {
        $narrowSidebar = Find-UiaElement -Driver $driver -AutomationId 'NavigationSidebar' -FromElement $main -TimeoutMs 2000
        if ($narrowSidebar) {
            $sbBr = Get-UiaElementProperty -Driver $driver -Element $narrowSidebar -Name 'BoundingRectangle'
            $dpiVal = if ($narrowBounds.Dpi -gt 0) { [double]$narrowBounds.Dpi } else { 96.0 }
            if ($sbBr -and $sbBr.width -gt 0) {
                $narrowSidebarLogical = [Math]::Round($sbBr.width * 96.0 / $dpiVal, 1)
            }
        }
    } catch { }
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-geometry-narrow-600' -ExpectedState 'Narrow 600px window geometry with auto-collapsed sidebar' `
        -Theme 'Light' -Width 600 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = ($narrowBounds.Width -le 640) -and ($narrowSidebarLogical -gt 0.0 -and $narrowSidebarLogical -le 80.0) -and (Test-Gate3HomeVisible -Driver $driver -Main $main -ProcessId $appPid); Width = $narrowBounds.Width; SidebarLogicalWidth = $narrowSidebarLogical })

    Set-Gate3WindowSize -Main $main -X 40 -Y 40 -Width 1400 -Height 850
    $null = Wait-UiaStableGeometry -Driver $driver -Element $main -TimeoutMs 4000
    $wideBounds = Get-VisualWindowBounds -Element $main
    $null = Invoke-Gate3Capture -Run $run -Driver $driver -Main $main -ProcessId $appPid `
        -ScenarioId 'gate3-geometry-wide-1400' -ExpectedState 'Wide 1400px window geometry' `
        -Theme 'Light' -Width 1400 -PaneMode 'single' `
        -Assertion ([pscustomobject]@{ Pass = ($wideBounds.Width -ge 1350) -and (Test-Gate3HomeVisible -Driver $driver -Main $main -ProcessId $appPid); Width = $wideBounds.Width })

    $exit = 0
} catch {
    Write-Gate3Log "GATE3_VISUAL_ERROR: $($_.Exception.Message)"
    $exit = 1
} finally {
    if ($deepRoot) {
        try {
            $extendedDeep = if ($deepRoot.StartsWith('\\?\')) { $deepRoot } else { "\\?\$deepRoot" }
            if ([IO.Directory]::Exists($extendedDeep)) {
                [IO.Directory]::Delete($extendedDeep, $true)
            }
        } catch { }
    }
    if ($ctx) {
        $null = Remove-UiaScenarioContext -Context $ctx -LogFn $log
    }
    $coverage = Compare-VisualScenarioCoverage -ExpectedScenarioIds $gate3ScenarioIds -Records $run.Records
    if (-not $coverage.Ok) {
        $reason = "missing=$($coverage.Missing -join ','); duplicate=$($coverage.Duplicates -join ','); unexpected=$($coverage.Unexpected -join ',')"
        Write-Gate3Log "GATE3_COVERAGE_FAIL: $reason"
        $exit = 1
    } else {
        Write-Gate3Log "GATE3_COVERAGE_PASS: $($coverage.Expected.Count) Gate 3 scenarios recorded exactly once"
    }
    $written = Write-VisualCaptureRun -Run $run
    Write-Gate3Log "manifest: $($written.Manifest)"
    Write-Gate3Log "summary:  $($written.Summary)"
}

$failedCount = @($run.Records | Where-Object { $_.status -eq 'FAIL' }).Count
if ($failedCount -gt 0 -and $exit -eq 0) { $exit = 1 }
exit $exit
