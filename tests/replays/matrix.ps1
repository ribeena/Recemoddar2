$ErrorActionPreference = 'Continue'
$proj   = 'D:\Modding\Recettear\TextureInserter\Recemoddar2'
$dst    = 'D:\Modding\Recettear\v2test'
$replay = "$proj\tests\replays\shop.txt"

function Shot([string]$name, [string[]]$extra) {
    $a = @('-ExecutionPolicy','Bypass','-File',"$proj\tests\run_in_game.ps1",
           '-Width','1280','-Height','720',
           '-CaptureFrame','1200','-LogLevel','1','-Replay',$replay,
           '-Seconds','45') + $extra
    & powershell @a 2>&1 | Select-String -Pattern 'PASS|FAIL|frame 1200|capture:'
    $bmp = "$dst\recemoddar2_capture.bmp"
    if (Test-Path $bmp) {
        Add-Type -AssemblyName System.Drawing
        $b = [System.Drawing.Bitmap]::FromFile($bmp)
        $b.Save("$proj\tests\$name.png", [System.Drawing.Imaging.ImageFormat]::Png)
        $b.Dispose()
        "saved $name"
    } else { "MISSING $name" }
}

Shot 'shop_point'   @('-Mode','windowed','-Filtering','1','-Mode2D','point','-Mode3D','point')
Shot 'shop_aniso'   @('-Mode','windowed','-Filtering','1','-Mode2D','linear','-Mode3D','aniso')
Shot 'shop_stretch' @('-Mode','windowed','-Aspect','stretch')
Shot 'shop_gray'    @('-Mode','windowed','-PostProcess','1','-Effect','grayscale','-Strength','1.0')
Shot 'shop_game'    @('-Mode','game')
