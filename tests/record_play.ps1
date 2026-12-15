# Interactive input recording for Recemoddar2.
#
# Double-click record_play.bat. It asks for a recording name and a one-line
# description, then opens a disposable test install of the game with the
# current d3d8.dll and the shipped [HUD] rules, and records every key edge.
#
#   * Walk to each screen worth showing and press F10 on it. F10 writes a
#     frame capture (recemoddar2_capture_hot<N>.bmp) and a layout dump for
#     that exact frame, so a screen without a replay route is still captured.
#   * Close the game window when you are done. The replay, the description
#     and the F10 captures are saved under tests\replays and tests\captures.
#
# The install lives in -Dest and is rebuilt (wiped) on every recording; it is
# seeded from the retail install's own save, so progress is your normal save.
# Nothing here touches v2test or the real game folder.

[CmdletBinding()]
param(
    # Folder name must contain "record": the harness deletes it first, so this
    # guard keeps a mistyped -Dest away from a real install.
    [string]$Dest   = "D:\Modding\Recettear\v2record",
    [int]$Width     = 1280,
    [int]$Height    = 720,
    [string]$Aspect = "wide",
    [int]$Seconds   = 3600,
    # Copy the mods currently installed in the playing copy, so the recording
    # looks like the game the user is testing.
    [string]$ModsDir = "D:\Modding\Recettear\v2test\mods"
)

$ErrorActionPreference = "Stop"

$here    = Split-Path -Parent $MyInvocation.MyCommand.Path
$project = Split-Path -Parent $here
$replays = Join-Path $here "replays"
$captures = Join-Path $here "captures"
$harness = Join-Path $here "run_in_game.ps1"
$hudIni  = Join-Path $project "recemoddar2.ini"

if (-not (Test-Path $harness)) { throw "run_in_game.ps1 not found next to this script." }
if (-not (Test-Path $hudIni))  { throw "Shipped recemoddar2.ini not found: $hudIni" }
if ((Split-Path -Leaf $Dest) -notmatch 'record') {
    throw ("Refusing to record into '$Dest': the harness wipes that folder. " +
           "Use a name that contains 'record'.")
}

New-Item -ItemType Directory -Path $replays -Force | Out-Null

$stamp = Get-Date -Format "yyyyMMdd_HHmm"

Write-Host ""
Write-Host "Recemoddar2 input recording"
Write-Host "==========================="
Write-Host "A clean test copy of the game opens with the current d3d8.dll and the"
Write-Host "shipped [HUD] rules. Walk to each screen, press F10 on it, then close"
Write-Host "the game window. The replay and captures are saved automatically."
Write-Host ""

$name = Read-Host "Recording name [rec_$stamp]"
if ($name) { $name = $name.Trim() } else { $name = "rec_$stamp" }
$name = $name -replace '[^A-Za-z0-9._-]', '_'
$name = $name.Trim('.', '_')
if (-not $name) { $name = "rec_$stamp" }

$base = $name
$n = 2
while ((Test-Path (Join-Path $replays "$name.txt")) -or
       (Test-Path (Join-Path $replays "$name.md"))) {
    $name = "${base}_$n"
    $n++
}

$desc = Read-Host "What will this recording show? (one line)"
if (-not $desc) { $desc = "(no description)" }
$desc = $desc.Trim()

$replay = Join-Path $replays "$name.txt"
if (Test-Path $replay) { Remove-Item -LiteralPath $replay -Force }

$harnessArgs = @{
    Dest     = $Dest
    Mode     = "windowed"
    Width    = $Width
    Height   = $Height
    Aspect   = $Aspect
    HudIni   = $hudIni
    MidHooks = 1
    LogLevel = 1
    LogMaxMB = 8
    Seconds  = $Seconds
    Record   = $replay
}
if ($ModsDir -and (Test-Path $ModsDir)) {
    $harnessArgs.ModsDir = $ModsDir
    Write-Host "Mods: $ModsDir"
} else {
    Write-Host "Mods: none (no mods folder at $ModsDir)"
}
Write-Host "Replay: $replay"
Write-Host ""

# Run the harness in a child process: it ends with `exit`, and it Add-Type's its
# input helper, neither of which should take this script down before the
# description file is written.
$ps = Join-Path $PSHOME "powershell.exe"
if (-not (Test-Path $ps)) { $ps = Join-Path $PSHOME "pwsh.exe" }
if (-not (Test-Path $ps)) { $ps = "powershell" }

$rc = 0
try {
    & $ps -NoProfile -ExecutionPolicy Bypass -File $harness @harnessArgs
    $rc = $LASTEXITCODE
} catch {
    Write-Host ""
    Write-Host "Recording stopped with an error: $($_.Exception.Message)"
    $rc = 1
}

$edges = 0
if (Test-Path $replay) {
    $edges = @(Get-Content -LiteralPath $replay -ErrorAction SilentlyContinue).Count
}

# Keep the evidence together: F10 frames, the log and the effective ini.
$shotDir = Join-Path $captures $name
$shots = @()
if (Test-Path $Dest) {
    $hot = @(Get-ChildItem -LiteralPath $Dest -Filter "recemoddar2_capture_hot*.bmp" -ErrorAction SilentlyContinue)
    if ($hot.Count -gt 0) {
        New-Item -ItemType Directory -Path $shotDir -Force | Out-Null
        foreach ($f in $hot) {
            Copy-Item -LiteralPath $f.FullName -Destination $shotDir -Force
            $shots += $f.Name
        }
    }
    foreach ($extra in @("recemoddar2.log", "recemoddar2.ini")) {
        $p = Join-Path $Dest $extra
        if (Test-Path $p) {
            New-Item -ItemType Directory -Path $shotDir -Force | Out-Null
            Copy-Item -LiteralPath $p -Destination $shotDir -Force
        }
    }
}

$replayRel = "tests\replays\$name.txt"
$shotRel   = "tests\captures\$name"

$md = @()
$md += "# $name"
$md += ""
$md += $desc
$md += ""
$md += "- Recorded: $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
$md += "- Replay: ``$replayRel`` ($edges edges)"
$md += "- Screen: ${Width}x${Height} $Aspect, mid-hooks on, shipped [HUD] rules"
if ($shots.Count -gt 0) {
    $md += "- F10 captures: ``$shotRel`` ($($shots.Count))"
}
$md += ""
$md += "Replay it with:"
$md += ""
$md += '```'
$md += "powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1 -Mode windowed -Width $Width -Height $Height -Aspect $Aspect -HudIni Recemoddar2\recemoddar2.ini -MidHooks 1 -Seconds 900 -Replay $replayRel"
$md += '```'
$md += ""
Set-Content -LiteralPath (Join-Path $replays "$name.md") -Value ($md -join "`r`n") -Encoding UTF8

Write-Host ""
Write-Host "==== recording ===="
if ($edges -le 1) {
    Write-Host "WARNING: the replay has $edges edges. If you did play, the game window"
    Write-Host "         never had focus while you pressed keys; record again."
    if ($rc -eq 0) { $rc = 1 }
} else {
    Write-Host "Replay:  $replay  ($edges edges)"
}
Write-Host "Details: $(Join-Path $replays "$name.md")"
if ($shots.Count -gt 0) {
    Write-Host "Frames:  $shotDir  ($($shots.Count) F10 captures)"
}
exit $rc
