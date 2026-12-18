# End-to-end CLI timings, including process startup, validation and file I/O.
param(
  [Parameter(Mandatory)][string]$Capture,
  [ValidateSet('Development','Release')][string]$Configuration = 'Development',
  [ValidateRange(3,101)][int]$Runs = 11
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$cli = Join-Path $root "Binaries/Windows_$Configuration/plasmaprof.exe"
$source = (Resolve-Path -LiteralPath $Capture).Path
$out = New-Item -ItemType Directory -Path (Join-Path $root ("Output/Benchmark/" + [guid]::NewGuid()))
function Measure-CommandMedian([string[]]$Arguments)
{
  $samples = for ($i = 0; $i -le $Runs; ++$i)
  {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    & $cli @Arguments | Out-Null
    $timer.Stop()
    if ($LASTEXITCODE) { throw "Failed: plasmaprof $Arguments" }
    if ($i -gt 0) { $timer.Elapsed.TotalMilliseconds }
  }
  $sorted = @($samples | Sort-Object)
  $middle = [math]::Floor($Runs / 2)
  [math]::Round(($sorted[$middle] + $sorted[$Runs - 1 - $middle]) / 2, 2)
}

foreach ($format in 'v2','v3','zstd')
{
  $file = Join-Path $out.FullName "$format.plprof"
  $write = Measure-CommandMedian @('repack', $source, $file, $format)
  $read = Measure-CommandMedian @('info', $file)
  $restored = Join-Path $out.FullName "from-$format.plprof"
  & $cli repack $file $restored v2
  if ($LASTEXITCODE -or (Get-FileHash $restored).Hash -ne (Get-FileHash (Join-Path $out.FullName 'v2.plprof')).Hash)
  { throw "Packet stream changed for $format" }
  [pscustomobject]@{ Format = $format; Bytes = (Get-Item $file).Length; RepackMs = $write; InfoMs = $read; Runs = $Runs }
}
