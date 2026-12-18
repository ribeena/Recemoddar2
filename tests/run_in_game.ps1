# Builds a clean, disposable test install of Recettear and runs it with the
# Recemoddar2 proxy installed as d3d8.dll.
#
# The retail folder is a heavily modded install (dxwrapper, dgVoodoo, SpecialK,
# ReShade, Recemoddar), so testing in place would be confounded. This script:
#   * hardlinks the read-only asset folders (same volume, so no 2 GB copy),
#   * copies only the small top-level files the game needs,
#   * drops the existing injectors by simply not including them,
#   * installs bin\Release\d3d8.dll + a test recemoddar2.ini,
#   * optionally launches the game, waits for frames, and reports the log.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File run_in_game.ps1
#   powershell -ExecutionPolicy Bypass -File run_in_game.ps1 -NoLaunch
#   powershell -ExecutionPolicy Bypass -File run_in_game.ps1 -Seconds 60

[CmdletBinding()]
param(
    [string]$Source = "D:\SteamLibrary\steamapps\common\Recettear",
    [string]$Dest   = "D:\Modding\Recettear\v2test",
    [int]$Seconds   = 60,
    [string]$Mode   = "game",
    [int]$Width     = 0,
    [int]$Height    = 0,
    [string]$Aspect = "game",
    [int]$CaptureFrame = 0,
    [string]$CaptureFrames = "",
    [int]$TestRecreateAt = 0,
    [int]$TestResetAt = 0,
    [int]$TestModeAt = 0,
    [int]$TestMode = -1,
    [int]$TestPage = 0,
    [int]$TestModeFrom = -1,
    [int]$TestModeHold = 60,
    [int]$LogLevel  = 2,
    # The log stops silently once this many MB are written, so raise it when a
    # test needs to cover a long stretch of gameplay.
    [int]$LogMaxMB  = 8,
    [int]$Filtering = 0,
    [string]$Mode2D = "linear",
    [string]$Mode3D = "aniso",
    [string]$ModeSprites = "point",
    [string]$ModeItems = "point",
    [string]$ModeMesh = "",
    [int]$Aniso     = 8,
    [int]$Models    = 0,
    [int]$ModelDebug = 0,
    [string]$ModelToggle = "",
    [string]$MissingSubsets = "skip",
    [string]$SkipMaterials = "",
    [string]$AnimateMaterials = "",
    [int]$AnimateFPS = 20,
    [string]$IndexMode = "primitive",
    [string]$Axis = "auto",
    [int]$TwoSided = 0,
    [int]$UseEmbeddedTextures = 1,
    [int]$Sprites = 0,
    [int]$SpritesDebug = 0,
    [int]$HudLogLayout = 0,
    [int]$HudLogFrom = 0,
    [string]$HudRules = "",
    # Read the [HUD] section from an existing ini (the shipped recemoddar2.ini)
    # instead of retyping rules on the command line. Inline `;` comments are
    # stripped; an explicit -HudRules wins.
    [string]$HudIni = "",
    [int]$MidHooks = 0,
    [int]$PostProcess = 0,
    [string]$Effect = "grayscale",
    [double]$Strength = 1.0,
    [switch]$AutoConfirm,
    [int]$ConfirmCount = 0,
    [string]$KeyScript = "",
    [string]$PressScript = "",
    [string]$MsgScript = "",
    # Post WM_KEYDOWN(VK) once the game has been in this mode for a moment, then
    # drop the hot-capture trigger a couple of seconds later. This is how the
    # pause menu is reached from a replay: the mode id is state, not a timestamp,
    # so replay drift cannot miss it.
    [int]$PauseWhenMode = -1,
    [double]$CaptureAfter = 2.5,
    [string]$Record = "",
    [string]$Replay = "",
    [string]$ModsDir = "",
    [string]$SeedFiles = "",
    [switch]$Focus,
    [string]$Injector = "D:\Documents\New OpenCode Project\recettear-re\build\proxies\dinput8.dll",
    [switch]$NoLaunch
)

$ErrorActionPreference = "Stop"

$here    = Split-Path -Parent $MyInvocation.MyCommand.Path
$project = Split-Path -Parent $here
$dll     = Join-Path $project "bin\Release\d3d8.dll"

if (-not (Test-Path $dll)) {
    throw "Build first: $dll not found (run build.bat Release)."
}
if (-not (Test-Path (Join-Path $Source "recettear.exe"))) {
    throw "Source does not look like Recettear: $Source"
}

$exe = Join-Path $Source "recettear.exe"
$exeSize = (Get-Item $exe).Length
if ($exeSize -ne 5268554) {
    throw ("Source recettear.exe is $exeSize bytes, expected retail 1.108 (5268554). " +
           "Refusing to test against an unknown build.")
}

# Only wipe a folder we created. The marker prevents nuking a real install.
$marker = Join-Path $Dest ".rec2test"
if (Test-Path $Dest) {
    if (Test-Path $marker) {
        Remove-Item -LiteralPath $Dest -Recurse -Force
    } else {
        throw "Destination exists and is not a Recemoddar2 test folder: $Dest"
    }
}
New-Item -ItemType Directory -Path $Dest -Force | Out-Null
Set-Content -LiteralPath $marker -Value "disposable Recemoddar2 test install"

function Link-Or-Copy([string]$Src, [string]$Dst) {
    $dir = Split-Path -Parent $Dst
    if (-not (Test-Path $dir)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    try {
        New-Item -ItemType HardLink -Path $Dst -Target $Src -Force | Out-Null
    } catch {
        Copy-Item -LiteralPath $Src -Destination $Dst -Force
    }
}

# Read-only assets: hardlink the whole tree.
$assetDirs = @("bgm", "bin", "ef", "xfile", "xfile2", "manual")
foreach ($name in $assetDirs) {
    $srcDir = Join-Path $Source $name
    if (-not (Test-Path $srcDir)) { continue }
    $files = Get-ChildItem -LiteralPath $srcDir -Recurse -File -ErrorAction SilentlyContinue
    foreach ($f in $files) {
        $rel = $f.FullName.Substring($Source.Length).TrimStart('\')
        Link-Or-Copy $f.FullName (Join-Path $Dest $rel)
    }
}

# Small top-level files the game reads or writes. Copied, never hardlinked,
# because the game may rewrite them (recet.ini on exit).
$topFiles = @(
    "recettear.exe", "bmpdata.bin", "lnkdatas.bin", "recet.ini",
    "steam_appid.txt", "metrics.txt", "recet_op.wmv",
    "save.dat", "_save.dat"
)
foreach ($name in $topFiles) {
    $p = Join-Path $Source $name
    if (Test-Path $p) { Copy-Item -LiteralPath $p -Destination (Join-Path $Dest $name) -Force }
}

# Install the proxy and a config for this run.
Copy-Item -LiteralPath $dll -Destination (Join-Path $Dest "d3d8.dll") -Force

# Optional texture overrides (Phase 3): copy a local folder to <Dest>\mods.
if ($ModsDir) {
    if (-not (Test-Path $ModsDir)) { throw "Mods dir not found: $ModsDir" }
    $modsDest = Join-Path $Dest "mods"
    Get-ChildItem -LiteralPath $ModsDir -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring((Resolve-Path $ModsDir).Path.Length).TrimStart('\')
        $dst = Join-Path $modsDest $rel
        $dir = Split-Path -Parent $dst
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        Copy-Item -LiteralPath $_.FullName -Destination $dst -Force
    }
    Write-Host "Mods copied to: $modsDest"
}

# Optional: copy a folder tree to <Dest> root (e.g. idx/recette.idx).  The .idx
# parser is archive-only, so the DLL applies a loose idx in memory; a manifest
# with an `animations` table takes precedence and needs no loose file.
if ($SeedFiles) {
    if (-not (Test-Path $SeedFiles)) { throw "Seed dir not found: $SeedFiles" }
    Get-ChildItem -LiteralPath $SeedFiles -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring((Resolve-Path $SeedFiles).Path.Length).TrimStart('\')
        $dst = Join-Path $Dest $rel
        $dir = Split-Path -Parent $dst
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        Copy-Item -LiteralPath $_.FullName -Destination $dst -Force
    }
    Write-Host "Seed files copied to: $Dest"
}

# Optional: the DirectInput injector from the RE project. Recettear ignores
# window messages, so this is the only reliable way to drive menus from a
# script. It is a dinput8.dll proxy that forces key state from a small file.
$keyFile = Join-Path $Dest "dikeys.txt"
$inputLog = Join-Path $Dest "dinput8.log"
$useInjector = ($KeyScript -ne "" -or $Record -ne "" -or $Replay -ne "")
if ($useInjector) {
    if (-not (Test-Path $Injector)) {
        throw "Input injector not built: $Injector (run recettear-re\tools\dinput8inject\build.bat)"
    }
    Copy-Item -LiteralPath $Injector -Destination (Join-Path $Dest "dinput8.dll") -Force
    Remove-Item -LiteralPath $keyFile -Force -ErrorAction SilentlyContinue
    $env:DINPUT8INJ_KEYS  = $keyFile
    $env:DINPUT8INJ_LOG   = $inputLog
    $env:DINPUT8INJ_MOUSE = (Join-Path $Dest "dimouse.txt")
    # Record mode captures the real key edges (scan code + ms) you press, so a
    # human can walk to any screen once and the harness can replay it exactly.
    if ($Record) { $env:DINPUT8INJ_RECORD = $Record } else { Remove-Item Env:DINPUT8INJ_RECORD -ErrorAction SilentlyContinue }
    if ($Replay) { $env:DINPUT8INJ_REPLAY = $Replay } else { Remove-Item Env:DINPUT8INJ_REPLAY -ErrorAction SilentlyContinue }
}

# Take the [HUD] rules from the shipped ini when asked, so a recording or a
# replay shows exactly what a normal run shows without a second copy of them.
if (-not $HudRules -and $HudIni) {
    if (-not (Test-Path $HudIni)) { throw "HUD ini not found: $HudIni" }
    $section = ""
    $hud = New-Object System.Collections.Generic.List[string]
    foreach ($raw in Get-Content -LiteralPath $HudIni) {
        if ($raw -match '^\s*\[(.+)\]\s*$') { $section = $Matches[1]; continue }
        if ($section -ine 'HUD') { continue }
        $line = $raw
        $cut = $line.IndexOf(';')
        if ($cut -ge 0) { $line = $line.Substring(0, $cut) }
        $line = $line.Trim()
        if ($line) { $hud.Add($line) }
    }
    if ($hud.Count -eq 0) { throw "No [HUD] rules in $HudIni" }
    $HudRules = ($hud -join "`r`n")
    Write-Host "HUD rules from $HudIni ($($hud.Count) rules)."
}

$ini = @"
[General]
LogLevel=$LogLevel
LogFile=recemoddar2.log
MaxLogMB=$LogMaxMB

[Proxy]
EnableDeviceHooks=1

[Display]
Mode=$Mode
Width=$Width
Height=$Height
Aspect=$Aspect
VSync=1
FPSCap=0
BarsColor=000000
CaptureFrame=$(if ($CaptureFrames) { ($CaptureFrames -replace '\s','') } else { $CaptureFrame })
CaptureFile=recemoddar2_capture.bmp
CaptureTrigger=capture.now
TestRecreateAt=$TestRecreateAt
TestResetAt=$TestResetAt
TestModeAt=$TestModeAt
TestMode=$TestMode
TestPage=$TestPage
TestModeFrom=$TestModeFrom
TestModeHold=$TestModeHold

[Widescreen]
LogLayout=$HudLogLayout
LogFrom=$HudLogFrom
EnableMidHooks=$MidHooks

[HUD]
$HudRules

[Filtering]
Enable=$Filtering
Mode2D=$Mode2D
Mode3D=$Mode3D
ModeSprites=$ModeSprites
ModeItems=$ModeItems
ModeMesh=$ModeMesh
MaxAnisotropy=$Aniso

[Models]
Enable=$Models
OverrideDir=mods
MissingSubsets=$MissingSubsets
SkipMaterials=$SkipMaterials
AnimateMaterials=$AnimateMaterials
AnimateFPS=$AnimateFPS
IndexMode=$IndexMode
Axis=$Axis
TwoSided=$TwoSided
UseEmbeddedTextures=$UseEmbeddedTextures
Debug=$ModelDebug
ToggleKey=$ModelToggle

[Sprites]
Enable=$Sprites
Debug=$SpritesDebug

[PostProcess]
Enable=$PostProcess
Effect=$Effect
Strength=$Strength
"@
Set-Content -LiteralPath (Join-Path $Dest "recemoddar2.ini") -Value $ini -Encoding ASCII

Write-Host "Test install: $Dest"
Write-Host "Assets hardlinked, injectors excluded, d3d8.dll installed."

if ($NoLaunch) {
    Write-Host "Skipping launch (-NoLaunch). Run: `"$Dest\recettear.exe`""
    return
}

$log = Join-Path $Dest "recemoddar2.log"
if (Test-Path $log) { Remove-Item -LiteralPath $log -Force }
$capture = Join-Path $Dest "recemoddar2_capture.bmp"
if (Test-Path $capture) { Remove-Item -LiteralPath $capture -Force }

# Multi-frame capture: CaptureFrames="900,2400,3600" writes
# recemoddar2_capture_900.bmp, ... and the run ends when the last one exists.
$captureList = @()
if ($CaptureFrames) {
    $captureList = @($CaptureFrames -split ',' | ForEach-Object { [int]$_.Trim() } |
                     Where-Object { $_ -gt 0 })
    if ($captureList.Count -gt 0) { $CaptureFrame = $captureList[0] }
}
Get-ChildItem -LiteralPath $Dest -Filter "recemoddar2_capture_*.bmp" -ErrorAction SilentlyContinue |
    Remove-Item -Force -ErrorAction SilentlyContinue

# DirectInput reads the raw keyboard state, so window messages are not enough.
# keybd_event injects into the same stream DirectInput samples.
function Initialize-Input {
    if (-not ("Rec2.Input" -as [type])) {
        Add-Type -Namespace Rec2 -Name Input -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam);
[DllImport("user32.dll", CharSet=CharSet.Ansi)] public static extern IntPtr FindWindowA(string cls, string title);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
[DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);
[DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
[DllImport("user32.dll")] public static extern bool AttachThreadInput(uint idAttach, uint idAttachTo, bool fAttach);
[DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hWnd);
[DllImport("user32.dll")] public static extern IntPtr SetActiveWindow(IntPtr hWnd);
[DllImport("user32.dll")] public static extern void SwitchToThisWindow(IntPtr hWnd, bool fAltTab);
'@
    }
}
function Force-Foreground([IntPtr]$hwnd) {
    # Minimise/restore is the most reliable way to hand foreground to a window
    # that was launched by a background process.
    [void][Rec2.Input]::ShowWindow($hwnd, 6)   # SW_MINIMIZE
    Start-Sleep -Milliseconds 250
    [void][Rec2.Input]::ShowWindow($hwnd, 9)   # SW_RESTORE
    Start-Sleep -Milliseconds 150

    $fg = [Rec2.Input]::GetForegroundWindow()
    $fgPid = [uint32]0
    $fgThread = [Rec2.Input]::GetWindowThreadProcessId($fg, [ref]$fgPid)
    $myThread = [Rec2.Input]::GetCurrentThreadId()
    if ($fgThread -ne 0 -and $fgThread -ne $myThread) {
        [void][Rec2.Input]::AttachThreadInput($myThread, $fgThread, $true)
    }
    [void][Rec2.Input]::BringWindowToTop($hwnd)
    [void][Rec2.Input]::SetActiveWindow($hwnd)
    [Rec2.Input]::SwitchToThisWindow($hwnd, $true)
    $ok = [Rec2.Input]::SetForegroundWindow($hwnd)
    if ($fgThread -ne 0 -and $fgThread -ne $myThread) {
        [void][Rec2.Input]::AttachThreadInput($myThread, $fgThread, $false)
    }
    return $ok
}
function Send-Key([byte]$vk) {
    [Rec2.Input]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 60
    [Rec2.Input]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
}
Initialize-Input

# "5:2C;f300:2C" = press DIK 0x2C (Z) at 5 s, then at game frame 300.
# Frame steps ("f" prefix) are stable across machines; seconds are not.
$steps = @()
if ($KeyScript) {
    foreach ($part in $KeyScript.Split(';')) {
        if (-not $part.Trim()) { continue }
        $kv = $part.Split(':')
        if ($kv.Count -ne 2) { throw "Bad -KeyScript step '$part' (expected time:DIK)" }
        if ($kv[0].StartsWith('f')) {
            $steps += [pscustomobject]@{ frame = [int]$kv[0].Substring(1); t = $null; dik = $kv[1] }
        } else {
            $steps += [pscustomobject]@{ frame = $null; t = [double]$kv[0]; dik = $kv[1] }
        }
    }
}
$stepIndex = 0
# Real keyboard presses (keybd_event) for keys the DirectInput replay proxy
# cannot deliver, e.g. ESC, which the game reads outside its bindings. Only use
# this without -Replay/-KeyScript: the injector replaces the keyboard device, so
# a real key would never be sampled.
$pressSteps = @()
if ($PressScript) {
    foreach ($part in $PressScript.Split(';')) {
        if (-not $part.Trim()) { continue }
        $kv = $part.Split(':')
        if ($kv.Count -ne 2) { throw "Bad -PressScript step '$part' (expected time:VK)" }
        $pressSteps += [pscustomobject]@{ t = [double]$kv[0]; vk = [Convert]::ToByte($kv[1], 16) }
    }
}
$pressIndex = 0
# Window-message presses: the engine opens the pause straight from
# WM_KEYDOWN(VK_ESCAPE) in its window procedure, so a posted message reaches it
# even when the window does not have focus (which blocks DirectInput).
$msgSteps = @()
if ($MsgScript) {
    foreach ($part in $MsgScript.Split(';')) {
        if (-not $part.Trim()) { continue }
        $kv = $part.Split(':')
        if ($kv.Count -ne 2) { throw "Bad -MsgScript step '$part' (expected time:VK)" }
        $msgSteps += [pscustomobject]@{ t = [double]$kv[0]; vk = [IntPtr][Convert]::ToInt32($kv[1], 16) }
    }
}
$msgIndex = 0
if ($msgSteps.Count -gt 0) { Write-Host ("Window-message keys queued: " + $msgSteps.Count) }
function Set-HeldKeys([string]$text) {
    if ($text) {
        Set-Content -LiteralPath $keyFile -Value $text -Encoding ASCII
    } else {
        Remove-Item -LiteralPath $keyFile -Force -ErrorAction SilentlyContinue
    }
}

if ($Record) {
    Write-Host "Recording input to $Record."
    Write-Host "The game stays open until you close its window (up to $Seconds s)."
} else {
    Write-Host "Launching recettear.exe; waiting up to $Seconds s for frames..."
}
$proc = Start-Process -FilePath (Join-Path $Dest "recettear.exe") `
    -WorkingDirectory $Dest -PassThru

$deadline = (Get-Date).AddSeconds($Seconds)
$start = Get-Date
$lastKey = $start
$activated = $false
$keyCount = 0
$sawFrames = $false
$lastFocusCheck = Get-Date
$recordSeen = $false
# Marker key for hot capture: F10 (DIK 0x44) is not bound in game, so pressing
# it during a recording writes the current frame instead of doing anything.
$trigger = Join-Path $Dest "capture.now"
Remove-Item -LiteralPath $trigger -ErrorAction SilentlyContinue
$recordLines = 0

# Replay: the injector's clock starts when it first polls the device, not when
# the process starts, so wait for its "replay started" line and honour the
# recorded F10 edges on that same timeline. A replay then produces the same hot
# captures and layout dumps the recording did, with no frame guessing.
$replayMarks = @()
if ($Replay) {
    if (-not (Test-Path $Replay)) { throw "Replay not found: $Replay" }
    foreach ($line in Get-Content -LiteralPath $Replay) {
        $p = "$line".Trim() -split '\s+'
        if ($p.Count -ge 3 -and $p[1] -eq '44' -and $p[2] -eq '1') {
            $replayMarks += [int]$p[0]
        }
    }
    $replayMarks = @($replayMarks | Sort-Object)
    if ($replayMarks.Count -gt 0) {
        Write-Host ("Replay markers: {0} recorded F10 capture(s) at {1} ms." -f
                    $replayMarks.Count, ($replayMarks -join ', '))
    }
}
$replayT0 = $null
$replayMarkIdx = 0
$escAt = $null
$escLeftAt = $null
$escCaptureDone = $false
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    if ($proc.HasExited) { break }

    if ($AutoConfirm -or $Record -or $Focus -or $Replay) {
        $proc.Refresh()
        if (-not $activated -and $proc.MainWindowHandle -ne [IntPtr]::Zero -and
            ((Get-Date) - $start).TotalSeconds -ge 4) {
            $ok = Force-Foreground $proc.MainWindowHandle
            Write-Host ("Focus game window: hwnd={0} ok={1} fg={2}" -f
                $proc.MainWindowHandle, $ok, ([Rec2.Input]::GetForegroundWindow() -eq $proc.MainWindowHandle))
            $activated = $true
        }
        if (($Record -or $Replay) -and $activated -and
            ((Get-Date) - $lastFocusCheck).TotalSeconds -ge 5) {
            # A recording is only useful if the game window actually has focus:
            # DirectInput reports the raw keyboard state only to the foreground
            # window, so a stray click on the terminal silently records nothing.
            # A replay has the same problem: the game ignores menus while it is
            # inactive even though the injector keeps advancing its clock.
            $lastFocusCheck = Get-Date
            $fg = [Rec2.Input]::GetForegroundWindow()
            if ($fg -ne $proc.MainWindowHandle) {
                $ok = Force-Foreground $proc.MainWindowHandle
                Write-Host ("Re-focus game window (foreground was {0}) ok={1}" -f $fg, $ok)
            }
            if ($Record -and -not $recordSeen -and (Test-Path $Record)) {
                $edges = @(Get-Content -LiteralPath $Record -ErrorAction SilentlyContinue).Count
                if ($edges -gt 1) {
                    $recordSeen = $true
                    Write-Host "Input is reaching the game ($edges edges recorded)."
                } elseif (((Get-Date) - $start).TotalSeconds -ge 90) {
                    Write-Host "WARNING: no keyboard input recorded yet - click the game window."
                }
            }
        }
        if ($Record -and (Test-Path $Record)) {
            $lines = @(Get-Content -LiteralPath $Record -ErrorAction SilentlyContinue)
            if ($lines.Count -gt $recordLines) {
                for ($i = $recordLines; $i -lt $lines.Count; $i++) {
                    $p = "$($lines[$i])".Trim() -split '\s+'
                    if ($p.Count -ge 3 -and $p[1] -eq '44' -and $p[2] -eq '1') {
                        New-Item -ItemType File -Path $trigger -Force | Out-Null
                        Write-Host "Marker: capturing the current frame."
                    }
                }
                $recordLines = $lines.Count
            }
        }
        if ($AutoConfirm -and $activated -and ((Get-Date) - $lastKey).TotalSeconds -ge 1.0 -and
            ($ConfirmCount -le 0 -or $keyCount -lt $ConfirmCount)) {
            Send-Key 0x5A   # Z = confirm
            $keyCount++
            $lastKey = Get-Date
        }
    }

    # Replay markers live outside the record/focus block: a plain -Replay run
    # sets none of those switches.
    if ($replayMarks.Count -gt 0 -and $replayMarkIdx -lt $replayMarks.Count) {
        if ($null -eq $replayT0 -and (Test-Path $inputLog)) {
            $txt = Get-Content -LiteralPath $inputLog -Raw -ErrorAction SilentlyContinue
            if ($txt -match 'replay started') {
                $replayT0 = Get-Date
                Write-Host "Replay clock started (injector's first poll)."
            }
        }
        if ($null -ne $replayT0) {
            $elapsed = ((Get-Date) - $replayT0).TotalMilliseconds
            while ($replayMarkIdx -lt $replayMarks.Count -and
                   $replayMarks[$replayMarkIdx] -le $elapsed) {
                New-Item -ItemType File -Path $trigger -Force | Out-Null
                Write-Host ("Marker: capturing at {0} ms (recorded F10)." -f
                            $replayMarks[$replayMarkIdx])
                $replayMarkIdx++
            }
        }
        if ($null -ne $replayT0 -and $replayMarkIdx -ge $replayMarks.Count -and
            ((Get-Date) - $replayT0).TotalMilliseconds -gt
            ($replayMarks[$replayMarks.Count - 1] + 6000)) {
            Write-Host "All replay markers captured; stopping the game."
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
            $sawFrames = $true
        }
    }

    if ($stepIndex -lt $steps.Count) {
        $step = $steps[$stepIndex]
        $due = $false
        if ($null -ne $step.frame) {
            $curFrame = -1
            if (Test-Path $log) {
                $tail = Get-Content -LiteralPath $log -Tail 24 -ErrorAction SilentlyContinue
                for ($i = $tail.Count - 1; $i -ge 0; $i--) {
                    if ($tail[$i] -match 'pulse (\d+)') { $curFrame = [int]$Matches[1]; break }
                }
            }
            if ($curFrame -ge $step.frame) { $due = $true }
        } elseif (((Get-Date) - $start).TotalSeconds -ge $step.t) {
            $due = $true
        }
        if ($due) {
            Set-HeldKeys ("0x" + $step.dik)
            Start-Sleep -Milliseconds 120
            Set-HeldKeys ""
            Write-Host ("Key step: {0} DIK 0x{1}" -f
                ($(if ($null -ne $step.frame) { "frame $($step.frame)" } else { "$($step.t)s" })),
                $step.dik)
            $stepIndex++
        }
    }

    if ($msgIndex -lt $msgSteps.Count) {
        $ms = $msgSteps[$msgIndex]
        if (((Get-Date) - $start).TotalSeconds -ge $ms.t) {
            $wp = [System.Diagnostics.Process]::GetProcessById($proc.Id)
            $wp.Refresh()
            $hw = $wp.MainWindowHandle
            if ($hw -ne [IntPtr]::Zero) {
                $okDown = [Rec2.Input]::PostMessage($hw, 0x100, $ms.vk, [IntPtr]::Zero)
                Start-Sleep -Milliseconds 60
                $okUp = [Rec2.Input]::PostMessage($hw, 0x101, $ms.vk, [IntPtr]::Zero)
                Write-Host ("Message key: {0}s VK 0x{1:X2} hwnd={2} down={3} up={4}" -f
                    $ms.t, $ms.vk, $hw, $okDown, $okUp)
            } else {
                Write-Host "Message key: game window not found"
            }
            $msgIndex++
        }
    }

    if ($pressIndex -lt $pressSteps.Count) {
        $ps = $pressSteps[$pressIndex]
        if (((Get-Date) - $start).TotalSeconds -ge $ps.t) {
            Send-Key $ps.vk
            Write-Host ("Real key: {0}s VK 0x{1:X2}" -f $ps.t, $ps.vk)
            $pressIndex++
        }
    }

    # ESC is posted repeatedly (once a second) while the trigger mode is up:
    # the first press can land while the screen is still fading in and is
    # simply dropped, and the mode only changes once the menu has opened.
    if ($PauseWhenMode -ge 0 -and -not $escCaptureDone) {
        $curMode = -1
        if (Test-Path $log) {
            $tail = Get-Content -LiteralPath $log -Tail 40 -ErrorAction SilentlyContinue
            for ($i = $tail.Count - 1; $i -ge 0; $i--) {
                if ($tail[$i] -match 'pulse \d+ t=\d+ mode=(\d+)') {
                    $curMode = [int]$Matches[1]; break
                }
            }
        }
        if ($curMode -eq $PauseWhenMode) {
            $last = if ($null -ne $escAt) { ((Get-Date) - $escAt).TotalSeconds } else { 99 }
            if ($last -ge 1.0) {
                $wp = [System.Diagnostics.Process]::GetProcessById($proc.Id)
                $wp.Refresh()
                $hw = $wp.MainWindowHandle
                if ($hw -ne [IntPtr]::Zero) {
                    [void][Rec2.Input]::PostMessage($hw, 0x100, [IntPtr]0x1B, [IntPtr]::Zero)
                    Write-Host "Pause: posted WM_KEYDOWN(VK_ESCAPE) in mode $curMode"
                    $escAt = Get-Date
                }
            }
            $escLeftAt = $null
        } elseif ($curMode -ge 0) {
            if ($null -eq $escLeftAt) { $escLeftAt = Get-Date }
            if ($null -ne $escAt -and
                ((Get-Date) - $escLeftAt).TotalSeconds -ge $CaptureAfter) {
                New-Item -ItemType File -Path $trigger -Force | Out-Null
                $escCaptureDone = $true
                Write-Host "Pause: capturing the settled screen (mode $curMode)"
            }
        }
    }

    if ($captureList.Count -gt 0) {
        $last = Join-Path $Dest ("recemoddar2_capture_{0}.bmp" -f $captureList[-1])
        if (Test-Path $last) { $sawFrames = $true; break }
    } elseif ($CaptureFrame -gt 0) {
        if (Test-Path $capture) { $sawFrames = $true; break }
    } elseif ($Record -and -not ($KeyScript -or $Replay)) {
        # Human recording session: keep the game alive until the window closes,
        # so the whole play-through can be captured into one replay file.
        if (Test-Path $log) { $sawFrames = $true }
    } elseif ($KeyScript -or $Replay) {
        # The script/replay decides when the run is done; keep polling state.
        if (Test-Path $log) { $sawFrames = $true }
    } elseif (Test-Path $log) {
        $text = Get-Content -LiteralPath $log -Raw -ErrorAction SilentlyContinue
        if ($text -match "presents=([1-9]\d*)") { $sawFrames = $true; break }
    }
}

if (-not $proc.HasExited) {
    Write-Host "Stopping the game (pid $($proc.Id))."
    Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
}

Write-Host ""
Write-Host "==== result ===="
if ($sawFrames) {
    Write-Host "PASS: the game created a device and presented frames through the proxy."
} elseif ($proc.HasExited) {
    Write-Host "FAIL: the game exited early (exit code $($proc.ExitCode))."
} else {
    Write-Host "INCONCLUSIVE: no frame summary appeared within $Seconds s."
}

Write-Host ""
Write-Host "==== log ($log) ===="
if (Test-Path $log) {
    Get-Content -LiteralPath $log -Tail 60
} else {
    Write-Host "(no log written)"
}

$capture = Join-Path $Dest "recemoddar2_capture.bmp"
if ($captureList.Count -gt 0) {
    foreach ($f in $captureList) {
        $ci = Get-Item -LiteralPath (Join-Path $Dest ("recemoddar2_capture_{0}.bmp" -f $f)) `
              -ErrorAction SilentlyContinue
        if ($ci) { Write-Host "Capture: $($ci.FullName) ($($ci.Length) bytes)" }
    }
} elseif (Test-Path $capture) {
    $ci = Get-Item -LiteralPath $capture
    Write-Host ""
    Write-Host "Capture: $($ci.FullName) ($($ci.Length) bytes)"
}

if (-not $sawFrames) { exit 1 }


