# Build a labelled contact sheet from capture BMPs so a multi-frame sweep can
# be triaged in one image.
#
#   powershell -File tests\capture_sheet.ps1 -Pattern 'recemoddar2_capture_*.bmp' -Out sheet.png
param(
    [Parameter(Mandatory = $true)][string]$Pattern,
    [Parameter(Mandatory = $true)][string]$Out,
    [int]$Cols = 4,
    [int]$TileWidth = 400
)

Add-Type -AssemblyName System.Drawing

$files = Get-ChildItem -Path $Pattern | Sort-Object Name
if ($files.Count -eq 0) { throw "no files match $Pattern" }

$probe = [System.Drawing.Image]::FromFile($files[0].FullName)
$tileHeight = [int]($TileWidth * $probe.Height / $probe.Width)
$probe.Dispose()

$rows = [int][math]::Ceiling($files.Count / $Cols)
$sheet = New-Object System.Drawing.Bitmap ($Cols * $TileWidth), ($rows * $tileHeight)
$g = [System.Drawing.Graphics]::FromImage($sheet)
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBilinear
$font = New-Object System.Drawing.Font("Consolas", 14, [System.Drawing.FontStyle]::Bold)

$i = 0
foreach ($f in $files) {
    $img = [System.Drawing.Image]::FromFile($f.FullName)
    $x = ($i % $Cols) * $TileWidth
    $y = [int][math]::Floor($i / $Cols) * $tileHeight
    $g.DrawImage($img, $x, $y, $TileWidth, $tileHeight)
    $label = $f.BaseName -replace '^recemoddar2_capture_', ''
    $g.DrawString($label, $font, [System.Drawing.Brushes]::Yellow, $x + 4, $y + 2)
    $img.Dispose()
    $i++
}

$g.Dispose()
$sheet.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$sheet.Dispose()
Write-Host "wrote $Out ($($files.Count) tiles)"
