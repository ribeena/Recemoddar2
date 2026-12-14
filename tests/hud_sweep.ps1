# Summarise the capture layout dumps in a run log: one stanza per captured
# frame, listing the batch rules that fired and every path-backed batch whose
# design bounds start at x=0 and span the full 640-unit canvas (the usual
# full-screen background suspects for `fill` rules).
#
#   powershell -File tests\hud_sweep.ps1 -Log recemoddar2.log [-Frames 8300,8400]
param(
    [Parameter(Mandatory = $true)][string]$Log,
    [string]$Frames = ''
)

$lines = Get-Content -LiteralPath $Log
$wanted = @{}
if ($Frames) { foreach ($f in ($Frames -split ',')) { $wanted[$f.Trim()] = $true } }

$current = $null
foreach ($line in $lines) {
    if ($line -match 'layout dump:.*present (\d+)') {
        $current = $matches[1]
        if ($wanted.Count -gt 0 -and -not $wanted.ContainsKey($current)) { $current = $null; continue }
        Write-Host ""
        Write-Host "=== present $current ==="
        continue
    }
    if ($null -eq $current) { continue }
    if ($line -notmatch '^\[1\] batch: (\S+)\s+(\S+)\s+tex=(\S+)\s+n=(\d+)\s+raw=(\S+)\s+design=(\S+)') {
        continue
    }
    $rule = $matches[1]
    $path = $matches[2]
    $design = $matches[6]
    $full = $path -notlike '(no*' -and $design -match '^0\.0,[\d.-]+\.\.640\.0,'
    if ($rule -ne 'centre' -or $full) {
        Write-Host ("  {0,-7} {1,-28} {2}" -f $rule, $path, $design)
    }
}
