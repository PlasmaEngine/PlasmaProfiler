# Offline only. Pass -SkipBuild for previously built Development targets in this checkout.
[CmdletBinding()]
param([switch]$SkipBuild)

$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    if (-not $SkipBuild) {
        foreach ($target in 'LineDemo','SamplingTest','PlasmaProfilerViewer') {
            if (Get-Process -Name PlasmaBuild,cl,link,msbuild,ninja,clang-cl -ErrorAction SilentlyContinue) {
                throw 'Another build is active. Retry when the host is idle.'
            }
            plasmabuild build $target -p Windows -a x64 -c Development -j 2 --no-cache
            if ($LASTEXITCODE -ne 0) { throw "PlasmaBuild failed for $target" }
        }
    }

    $bin = 'Binaries\Windows_Development'
    $result = & "$bin\LineDemo.exe"
    if ($LASTEXITCODE -ne 0 -or $result -ne '55fc0bae') { throw 'Unexpected demo checksum' }
    & "$bin\SamplingTest.exe" "$bin\LineDemo.exe" "$bin\LineDemo.pdb" 'Code\Samples\LineDemo\main.cpp'
    if ($LASTEXITCODE -ne 0) { throw 'Sampling fixtures or DIA validation failed' }

    Add-Type -AssemblyName System.Drawing
    $out = New-Item -ItemType Directory -Path 'Output\Sampling' -Force
    function Save-SamplingSnapshot([string]$Name, [string[]]$Gestures) {
        $bmp = Join-Path $out.FullName "$Name.bmp"
        & "$bin\PlasmaProfiler.exe" --sample-demo --snapshot $bmp --size 1440x900 @Gestures
        if ($LASTEXITCODE -ne 0) { throw "Snapshot failed for $Name" }
        $image = [Drawing.Bitmap]::new($bmp)
        try {
            $image.Save((Join-Path $out.FullName "$Name.png"),[Drawing.Imaging.ImageFormat]::Png)
        } finally {
            $image.Dispose()
        }
    }
    Save-SamplingSnapshot 'tree' @()
    Save-SamplingSnapshot 'first' @('--click','1170,68')
    Save-SamplingSnapshot 'second' @('--click','1275,68')
    Save-SamplingSnapshot 'sparse' @('--click','1275,68','--click','115,372')
    Save-SamplingSnapshot 'flame' @('--click','385,215')
    Save-SamplingSnapshot 'flame-fold' @('--click','385,215','--click','90,780')
    Save-SamplingSnapshot 'narrow' @('--drag','15,105,36,105')
    Save-SamplingSnapshot 'idle' @('--click','1354,68')

    # At the fixed size above, the source pane starts at 37% + 16 px.
    # Inspect only the gutter, never compare antialiased text pixels.
    function Get-HotGutter([string]$Name) {
        $image = [Drawing.Bitmap]::new((Join-Path $out.FullName "$Name.png"))
        try {
            $x = [int][Math]::Floor($image.Width * 0.37) + 11
            for ($y = 322; $y -lt 784; ++$y) {
                $pixel = $image.GetPixel($x, $y)
                if ($pixel.R -gt 200 -and $pixel.G -lt 135 -and $pixel.B -lt 135) { return $y }
            }
            return -1
        } finally {
            $image.Dispose()
        }
    }
    $first = Get-HotGutter 'first'
    $second = Get-HotGutter 'second'
    if ($first -lt 0 -or $second - $first -ne 87) { throw 'Expected HOT to move three lines from Run 23 to 26' }
    if ((Get-HotGutter 'flame') -ne (Get-HotGutter 'tree') -or (Get-HotGutter 'flame-fold') -lt 0) {
        throw 'Unexpected flame graph selection'
    }
    foreach ($name in 'sparse','narrow','idle') {
        if ((Get-HotGutter $name) -ge 0) { throw "Unexpected HOT marker in $name" }
    }
    Write-Output "Verified red gutters at y=$first and y=$second, tree/flame selection and sparse/empty suppression."
    Write-Output "Headless screenshots in $($out.FullName)"
} finally {
    Pop-Location
}
