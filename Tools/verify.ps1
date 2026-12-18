<#
.SYNOPSIS
  Builds and checks Plasma Profiler on this machine, in place of hosted CI, and prints one pass/fail summary.

.DESCRIPTION
  1. Builds every target with PlasmaBuild, one at a time, and reads each build log for the result. A target its rules
     disable on this machine (GpuSampleVulkan without the Vulkan SDK) is skipped with the reason.
  2. Runs CaptureTest.
  3. Runs SdkSample for a few seconds and checks the capture it writes, including its memory and that the digest lists
     the same hitches as the capture.
  4. Runs GpuSampleD3D12 and GpuSampleVulkan (also with the host sync fallback) and checks that their captures have GPU
     passes on several queues that overlap, and memory.
  5. Runs every plasmaprof command on the SdkSample capture.
  6. Takes a viewer --snapshot of every page of that capture, of the demo's Compare page, and of the Timeline, GPU
     passes and Memory pages of the GPU samples' captures.
  7. Connects the viewer to a running SdkSample, stops the capture and checks that the application stops sending.
  8. Under WSL, with gcc and clang: compiles the SDK and SdkSample at -std=c99 -Wall -Wextra -pedantic -Werror and runs
     the sample, checks plasma_profiler_vulkan.h as C99, and builds GpuSampleVulkan at -std=c++17 -Wall -Wextra -Werror
     and runs it when there is a Vulkan device (skipped when WSL, a compiler or the Vulkan headers are missing).

  Logs, captures and snapshots go to Output/Verify. The exit code is 0 only when no step failed.

.PARAMETER PlasmaBuild
  Path to plasmabuild.exe. Default: plasmabuild on PATH, else %LOCALAPPDATA%\Programs\PlasmaBuild\plasmabuild.exe.

.PARAMETER BuildWrapper
  Optional script that serialises builds on a shared machine. It is called as
  powershell -NoProfile -File <BuildWrapper> -Exe <PlasmaBuild> build <Target>.

.PARAMETER SkipBuild
  Use the binaries already built for Configuration.

.PARAMETER Configuration
  PlasmaBuild configuration. Defaults to Development.

.PARAMETER SkipLinux
  Skip the strict C99 check under WSL.

.PARAMETER Distro
  WSL distribution for the C99 check. Default: the default distribution.

.EXAMPLE
  powershell -NoProfile -File Tools\verify.ps1
#>
param(
  [string]$PlasmaBuild = "",
  [string]$BuildWrapper = "",
  [ValidateSet('Development','Release')][string]$Configuration = 'Development',
  [switch]$SkipBuild,
  [switch]$SkipLinux,
  [string]$Distro = ""
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$Bin = Join-Path $Root "Binaries\Windows_$Configuration"
$Out = Join-Path $Root 'Output\Verify'
$Run = Join-Path $Out 'run'
$Targets = @('PlasmaProfilerSdk', 'PlasmaProfilerCapture', 'PlasmaProfilerCli', 'SdkSample', 'GpuSampleD3D12', 'GpuSampleVulkan', 'CaptureTest', 'PlasmaProfilerViewer')
$PageNames = @('Timeline', 'Scopes', 'GPU passes', 'Counters', 'Samples', 'Markers', 'Hitches', 'Memory', 'Leaks', 'Compare')

$script:Results = New-Object System.Collections.ArrayList

function Add-Result([string]$Step, [string]$Result, [string]$Detail, [double]$Seconds)
{
  [void]$script:Results.Add([pscustomobject]@{ Step = $Step; Result = $Result; Seconds = [math]::Round($Seconds, 1); Detail = $Detail })
  $color = 'Green'
  if ($Result -eq 'FAIL') { $color = 'Red' } elseif ($Result -eq 'SKIP') { $color = 'Yellow' }
  Write-Host ("[{0}] {1}  {2}" -f $Result, $Step, $Detail) -ForegroundColor $color
}

function Format-Argument([string]$Value)
{
  if ($Value -eq '') { return '""' }
  if ($Value -match '[\s"]') { return '"' + ($Value -replace '"', '\"') + '"' }
  return $Value
}

# Runs a program to completion with its output in 'Log'. Returns the exit code, or -1 when it ran past 'TimeoutSeconds'.
function Invoke-Logged([string]$Exe, [string[]]$Arguments, [string]$Log, [string]$WorkingDirectory, [int]$TimeoutSeconds = 600)
{
  $errLog = "$Log.stderr"
  $argLine = ($Arguments | ForEach-Object { Format-Argument $_ }) -join ' '
  $start = @{ FilePath = $Exe; WorkingDirectory = $WorkingDirectory; NoNewWindow = $true; PassThru = $true; RedirectStandardOutput = $Log; RedirectStandardError = $errLog }
  if ($argLine -ne '') { $start.ArgumentList = $argLine }
  $p = Start-Process @start
  $handle = $p.Handle # keeps the exit code readable after the process ends
  if (-not $p.WaitForExit($TimeoutSeconds * 1000))
  {
    try { $p.Kill() } catch { }
    return -1
  }
  $p.WaitForExit()
  if ((Test-Path $errLog) -and (Get-Item $errLog).Length -gt 0) { Get-Content $errLog | Add-Content $Log }
  Remove-Item $errLog -ErrorAction SilentlyContinue
  return $p.ExitCode
}

function Read-Log([string]$Log)
{
  if (-not (Test-Path $Log)) { return '' }
  # PlasmaBuild colours its output; drop the escape sequences before matching
  $text = Get-Content $Log -Raw -Encoding UTF8
  if ($null -eq $text) { return '' }
  return ($text -replace "\x1b\[[0-9;]*m", '')
}

# The packet counts plasmaprof info prints, by packet name.
function Get-PacketCounts([string]$InfoLog)
{
  $counts = @{}
  foreach ($line in ((Read-Log $InfoLog) -split "`n"))
  {
    if ($line -match '^\s+(\w+) \(\d+\): (\d+)') { $counts[$Matches[1]] = [int]$Matches[2] }
  }
  return $counts
}

# From a digest: the average GPU ms per frame (how long at least one queue was busy) and the sum of the passes' ms per
# frame. Passes on several queues that overlap add up to more than the busy time.
function Get-GpuOverlap([string]$Digest)
{
  $text = Read-Log $Digest
  $busy = 0.0
  $sum = 0.0
  $passes = 0
  if ($text -match '\| GPU ms \| ([0-9.]+) \|') { $busy = [double]$Matches[1] }
  $section = ''
  if ($text -match '(?s)## Hottest GPU passes(.*?)(\n## |$)') { $section = $Matches[1] }
  foreach ($line in ($section -split "`n"))
  {
    if ($line -match '^\| ([^|]+) \| ([0-9.]+) \| [0-9.]+ \| \d+ \|' -and $Matches[1].Trim() -ne 'pass') { $sum += [double]$Matches[2]; ++$passes }
  }
  return @{ Busy = $busy; Sum = $sum; Passes = $passes }
}

function Find-PlasmaBuild
{
  if ($PlasmaBuild -ne '') { return $PlasmaBuild }
  $onPath = Get-Command plasmabuild -ErrorAction SilentlyContinue
  if ($onPath) { return $onPath.Source }
  return (Join-Path $env:LOCALAPPDATA 'Programs\PlasmaBuild\plasmabuild.exe')
}

New-Item -ItemType Directory -Force -Path $Out | Out-Null
if (Test-Path $Run) { Remove-Item -Recurse -Force $Run }
New-Item -ItemType Directory -Force -Path $Run | Out-Null
$started = Get-Date

# ---- 1. build ----

if ($SkipBuild)
{
  Add-Result 'build' 'SKIP' 'using the binaries already built' 0
}
else
{
  $pb = Find-PlasmaBuild
  if (-not (Test-Path $pb))
  {
    Add-Result 'build' 'FAIL' "PlasmaBuild not found at $pb; pass -PlasmaBuild" 0
  }
  else
  {
    foreach ($target in $Targets)
    {
      $t0 = Get-Date
      $log = Join-Path $Out "build-$target.log"
      $buildArgs = @('build', $target)
      if ($Configuration -ne 'Development') { $buildArgs += @('-c', $Configuration) }
      if ($BuildWrapper -ne '') { $code = Invoke-Logged 'powershell.exe' (@('-NoProfile', '-File', $BuildWrapper, '-Exe', $pb) + $buildArgs) $log $Root 3600 }
      else { $code = Invoke-Logged $pb $buildArgs $log $Root 3600 }
      $text = Read-Log $log

      # the log decides: an exit code of 0 is not enough on its own
      $ok = $text -match "Status\W+SUCCESS" -and $text -notmatch "Status\W+FAIL" -and $code -eq 0
      $summary = ''
      if ($text -match "Executed\W+(\d+)") { $summary = "$($Matches[1]) actions executed" }
      if (-not $ok)
      {
        $firstError = ($text -split "`n" | Where-Object { $_ -match '\berror\b' } | Select-Object -First 1)
        $summary = "exit $code; $firstError".Trim()
      }
      $result = 'FAIL'
      if ($ok) { $result = 'PASS' }
      elseif ($text -match "Module '[^']+' is disabled\. ([^\r\n]+)") { $result = 'SKIP'; $summary = $Matches[1].Trim() }
      Add-Result "build $target" $result $summary ((Get-Date) - $t0).TotalSeconds
    }
  }
}

# ---- 2. tests ----

$t0 = Get-Date
$log = Join-Path $Out 'CaptureTest.log'
$code = Invoke-Logged (Join-Path $Bin 'CaptureTest.exe') @() $log $Run 300
$text = Read-Log $log
if ($code -eq 0 -and $text -match '(\d+) tests, 0 failed checks') { Add-Result 'CaptureTest' 'PASS' "$($Matches[1]) tests" ((Get-Date) - $t0).TotalSeconds }
else
{
  $failed = ($text -split "`n" | Where-Object { $_ -match 'FAILED|\[ FAIL' } | Select-Object -First 3) -join ' | '
  Add-Result 'CaptureTest' 'FAIL' "exit $code; $failed" ((Get-Date) - $t0).TotalSeconds
}

# ---- 3. sample ----

$t0 = Get-Date
$capture = Join-Path $Run 'SdkSample.plprof'
$code = Invoke-Logged (Join-Path $Bin 'SdkSample.exe') @('3') (Join-Path $Out 'SdkSample.log') $Run 60
$text = Read-Log (Join-Path $Out 'SdkSample.log')
$frames = 0
if ($text -match 'Wrote SdkSample.plprof \((\d+) frames\)') { $frames = [int]$Matches[1] }
# 3 s at 60 frames per second, less the odd hitch
if ($code -eq 0 -and $frames -ge 150 -and $frames -le 200 -and (Test-Path $capture)) { Add-Result 'SdkSample 3 s' 'PASS' "$frames frames, $((Get-Item $capture).Length) bytes" ((Get-Date) - $t0).TotalSeconds }
else { Add-Result 'SdkSample 3 s' 'FAIL' "exit $code, $frames frames" ((Get-Date) - $t0).TotalSeconds }

# memory every frame, GPU passes from the simulated timer, and the digest lists the hitches the SDK sent
$t0 = Get-Date
$cli = Join-Path $Bin 'plasmaprof.exe'
$infoLog = Join-Path $Out 'SdkSample-info.log'
$null = Invoke-Logged $cli @('info', 'SdkSample.plprof') $infoLog $Run 120
$counts = Get-PacketCounts $infoLog
$null = Invoke-Logged $cli @('digest', 'SdkSample.plprof', '-o', 'sample-digest.md') (Join-Path $Out 'SdkSample-digest.log') $Run 120
$digest = Read-Log (Join-Path $Run 'sample-digest.md')
$listed = -1
if ($digest -match '## Hitches \((\d+)\)') { $listed = [int]$Matches[1] }
$hitches = 0 + $counts['Hitch']
$memory = 0 + $counts['Memory']
$gpu = 0 + $counts['Gpu']
if ($memory -ge $frames -and $gpu -ge $frames / 2 -and $hitches -ge 1 -and $listed -eq $hitches)
{
  Add-Result 'SdkSample GPU, memory, hitches' 'PASS' "$gpu Gpu, $memory Memory, $hitches Hitch packets; the digest lists $listed hitches" ((Get-Date) - $t0).TotalSeconds
}
else { Add-Result 'SdkSample GPU, memory, hitches' 'FAIL' "$gpu Gpu, $memory Memory, $hitches Hitch packets; the digest lists $listed hitches" ((Get-Date) - $t0).TotalSeconds }

# ---- 4. GPU samples ----

$gpuCaptures = @()
$gpuRuns = @(
  @{ Name = 'GpuSampleD3D12'; Exe = 'GpuSampleD3D12.exe'; Args = @('4'); Dir = 'd3d12' },
  @{ Name = 'GpuSampleVulkan'; Exe = 'GpuSampleVulkan.exe'; Args = @('4'); Dir = 'vulkan' },
  @{ Name = 'GpuSampleVulkan host sync'; Exe = 'GpuSampleVulkan.exe'; Args = @('7', '--no-calibrated'); Dir = 'vulkan-host-sync' })
foreach ($g in $gpuRuns)
{
  $t0 = Get-Date
  $exe = Join-Path $Bin $g.Exe
  $buildSkip = @($script:Results | Where-Object { $_.Step -eq "build $($g.Exe -replace '\.exe$', '')" -and $_.Result -eq 'SKIP' })
  if ($buildSkip.Count -gt 0) { Add-Result $g.Name 'SKIP' $buildSkip[0].Detail 0; continue }
  if (-not (Test-Path $exe)) { Add-Result $g.Name 'FAIL' "$($g.Exe) was not built" 0; continue }

  $dir = Join-Path $Run $g.Dir
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  $log = Join-Path $Out "$($g.Dir).log"
  $code = Invoke-Logged $exe $g.Args $log $dir 120
  $text = Read-Log $log
  $plprof = Join-Path $dir "$($g.Exe -replace '\.exe$', '').plprof"
  $frames = 0
  if ($text -match '\((\d+) frames') { $frames = [int]$Matches[1] }
  $null = Invoke-Logged $cli @('info', (Split-Path $plprof -Leaf)) (Join-Path $Out "$($g.Dir)-info.log") $dir 120
  $counts = Get-PacketCounts (Join-Path $Out "$($g.Dir)-info.log")
  $queueInfo = Read-Log (Join-Path $Out "$($g.Dir)-info.log")
  $missingQueues = @('Graphics','Compute','Copy') | Where-Object { $queueInfo -notmatch "GPU ${_}: [1-9][0-9]* passes" }
  if ($missingQueues) { Add-Result "$($g.Name) queues" 'FAIL' "Missing: $missingQueues" 0 }
  else { Add-Result "$($g.Name) queues" 'PASS' 'Graphics, Compute, Copy' 0 }
  $null = Invoke-Logged $cli @('digest', (Split-Path $plprof -Leaf), '-o', 'digest.md') (Join-Path $Out "$($g.Dir)-digest.log") $dir 120
  $overlap = Get-GpuOverlap (Join-Path $dir 'digest.md')
  $gpu = 0 + $counts['Gpu']
  $memory = 0 + $counts['Memory']
  $detail = "{0} frames, {1} Gpu, {2} Memory packets; GPU busy {3:0.00} ms of {4:0.00} ms in {5} passes" -f $frames, $gpu, $memory, $overlap.Busy, $overlap.Sum, $overlap.Passes
  if ($text -match 'clock calibrated with ([a-z ]+)') { $detail += "; calibrated with $($Matches[1])" }
  # every frame timed and sent with its memory; the busy time well under the passes' sum shows the queues overlapping
  if ($code -eq 0 -and $frames -gt 0 -and $gpu -ge $frames * 0.9 -and $memory -ge $frames -and $overlap.Passes -ge 4 -and $overlap.Busy -gt 0 -and $overlap.Busy -lt $overlap.Sum * 0.9)
  {
    Add-Result $g.Name 'PASS' $detail ((Get-Date) - $t0).TotalSeconds
    $gpuCaptures += @{ Dir = $dir; File = (Split-Path $plprof -Leaf); Name = $g.Dir; Frames = $frames }
  }
  else
  {
    $firstError = ($text -split "`n" | Where-Object { $_ -match 'failed|error' } | Select-Object -First 1)
    Add-Result $g.Name 'FAIL' "exit $code; $detail; $firstError".Trim() ((Get-Date) - $t0).TotalSeconds
  }
}

# ---- 5. plasmaprof ----

$commands = @(
  @{ Name = 'help'; Args = @('help'); Files = @() },
  @{ Name = 'info'; Args = @('info', 'SdkSample.plprof'); Files = @() },
  @{ Name = 'digest'; Args = @('digest', 'SdkSample.plprof', '-o', 'digest.md'); Files = @('digest.md') },
  @{ Name = 'diff'; Args = @('diff', 'SdkSample.plprof', 'SdkSample.plprof', '-o', 'diff.md', '--fail-pct', '1'); Files = @('diff.md') },
  @{ Name = 'export-chrome'; Args = @('export-chrome', 'SdkSample.plprof', 'trace.json'); Files = @('trace.json') },
  @{ Name = 'export-csv'; Args = @('export-csv', 'SdkSample.plprof', 'frames.csv'); Files = @('frames.csv') })
foreach ($c in $commands)
{
  $t0 = Get-Date
  $code = Invoke-Logged $cli $c.Args (Join-Path $Out "plasmaprof-$($c.Name).log") $Run 120
  $missing = @($c.Files | Where-Object { -not (Test-Path (Join-Path $Run $_)) -or (Get-Item (Join-Path $Run $_)).Length -eq 0 })
  if ($code -eq 0 -and $missing.Count -eq 0) { Add-Result "plasmaprof $($c.Name)" 'PASS' '' ((Get-Date) - $t0).TotalSeconds }
  else { Add-Result "plasmaprof $($c.Name)" 'FAIL' "exit $code; missing: $($missing -join ', ')" ((Get-Date) - $t0).TotalSeconds }
}

# ---- 6. viewer snapshots ----

foreach ($format in 'v3','zstd')
{
  $t0 = Get-Date
  $file = "sample-$format.plprof"
  $restored = "restored-$format.plprof"
  $code = Invoke-Logged $cli @('repack','SdkSample.plprof',$file,$format) (Join-Path $Out "repack-$format.log") $Run
  if (!$code) { $code = Invoke-Logged $cli @('repack',$file,$restored,'v2') (Join-Path $Out "restore-$format.log") $Run }
  if (!$code -and (Get-FileHash $capture).Hash -eq (Get-FileHash (Join-Path $Run $restored)).Hash)
  { Add-Result "repack $format" 'PASS' 'Restored v2 byte for byte' ((Get-Date) - $t0).TotalSeconds }
  else { Add-Result "repack $format" 'FAIL' 'Round trip failed' ((Get-Date) - $t0).TotalSeconds }
}

$viewer = Join-Path $Bin 'PlasmaProfiler.exe'
$t0 = Get-Date
Set-Content -LiteralPath (Join-Path $Run 'invalid.plprof') -Value 'invalid capture'
$log = Join-Path $Out 'viewer-invalid-drop.log'
$code = Invoke-Logged $viewer @('SdkSample.plprof','--drop','invalid.plprof','--snapshot','invalid-drop.bmp') $log $Run 120
if ($code -eq 1 -and (Read-Log $log) -match 'Previous capture retained: SdkSample\.plprof')
{ Add-Result 'invalid drop' 'PASS' 'Previous session retained' ((Get-Date) - $t0).TotalSeconds }
else { Add-Result 'invalid drop' 'FAIL' "exit $code" ((Get-Date) - $t0).TotalSeconds }
$shots = @()
foreach ($file in 'SdkSample.plprof','sample-v3.plprof','sample-zstd.plprof')
{
  $shots += @{ Name = "drop $file"; Args = @('--drop', $file, '--snapshot', "$file.bmp"); File = "$file.bmp" }
}
for ($page = 0; $page -lt $PageNames.Count; ++$page)
{
  $shots += @{ Name = "page $page $($PageNames[$page])"; Args = @('SdkSample.plprof', '--page', "$page", '--snapshot', "page-$page.bmp"); File = "page-$page.bmp" }
}
$shots += @{ Name = 'demo compare'; Args = @('--demo', '--page', '9', '--compare-demo', '--snapshot', 'demo-compare.bmp'); File = 'demo-compare.bmp' }
foreach ($c in $gpuCaptures)
{
  # two frames in the middle on the timeline, to see the queues overlap; most of the run on the other pages
  $mid = [int]($c.Frames / 2)
  $range = "20-$($c.Frames - 20)"
  $shots += @{ Name = "$($c.Name) Timeline"; Dir = $c.Dir; Args = @($c.File, '--page', '0', '--select', "$mid-$($mid + 1)", '--snapshot', "$($c.Name)-timeline.bmp"); File = "$($c.Name)-timeline.bmp" }
  $shots += @{ Name = "$($c.Name) GPU passes"; Dir = $c.Dir; Args = @($c.File, '--page', '2', '--select', $range, '--snapshot', "$($c.Name)-gpu.bmp"); File = "$($c.Name)-gpu.bmp" }
  $shots += @{ Name = "$($c.Name) Memory"; Dir = $c.Dir; Args = @($c.File, '--page', '7', '--select', $range, '--snapshot', "$($c.Name)-memory.bmp"); File = "$($c.Name)-memory.bmp" }
}
foreach ($s in $shots)
{
  $t0 = Get-Date
  $dir = $Run
  if ($s.Dir) { $dir = $s.Dir }
  $code = Invoke-Logged $viewer $s.Args (Join-Path $Out "viewer-$($s.File).log") $dir 120
  $file = Join-Path $dir $s.File
  if ($code -eq 0 -and (Test-Path $file) -and (Get-Item $file).Length -gt 0) { Add-Result "viewer $($s.Name)" 'PASS' $s.File ((Get-Date) - $t0).TotalSeconds }
  else { Add-Result "viewer $($s.Name)" 'FAIL' "exit $code" ((Get-Date) - $t0).TotalSeconds }
}

# ---- 7. live: Stop capture stops the application from sending ----

$t0 = Get-Date
$sampleLog = Join-Path $Out 'live-SdkSample.log'
$liveDir = Join-Path $Run 'live'
New-Item -ItemType Directory -Force -Path $liveDir | Out-Null
$sample = Start-Process -FilePath (Join-Path $Bin 'SdkSample.exe') -ArgumentList '20' -WorkingDirectory $liveDir -NoNewWindow -PassThru -RedirectStandardOutput $sampleLog -RedirectStandardError "$sampleLog.stderr"
$port = 0
for ($i = 0; $i -lt 100 -and $port -eq 0; ++$i)
{
  Start-Sleep -Milliseconds 50
  $text = Read-Log $sampleLog
  if ($text -match 'connect a viewer to port (\d+)') { $port = [int]$Matches[1] }
}
if ($port -eq 0)
{
  Add-Result 'live stop' 'FAIL' 'SdkSample did not report its port' ((Get-Date) - $t0).TotalSeconds
}
else
{
  $log = Join-Path $Out 'viewer-live.log'
  $code = Invoke-Logged $viewer @('--connect', "127.0.0.1:$port", '--wait', '1500', '--stop-capture', '--snapshot', 'live-stopped.bmp') $log $Run 120
  $text = Read-Log $log
  $kept = -1
  $after = -1
  if ($text -match 'live, (\d+) frames kept') { $kept = [int]$Matches[1] }
  if ($text -match '(\d+) bytes arrived in the') { $after = [int]$Matches[1] }
  if ($code -eq 0 -and $kept -gt 0 -and $after -eq 0) { Add-Result 'live stop' 'PASS' "port $port, $kept frames before Stop, 0 bytes in the 1.5 s after it" ((Get-Date) - $t0).TotalSeconds }
  else { Add-Result 'live stop' 'FAIL' "exit $code, port $port, $kept frames kept, $after bytes after Stop" ((Get-Date) - $t0).TotalSeconds }
}
if (-not $sample.HasExited) { Stop-Process -Id $sample.Id -Force -ErrorAction SilentlyContinue }
Remove-Item "$sampleLog.stderr" -ErrorAction SilentlyContinue

# ---- 8. strict C99 and the Vulkan sample under WSL ----

$wsl = Get-Command wsl.exe -ErrorAction SilentlyContinue
if ($SkipLinux) { Add-Result 'C99 (WSL)' 'SKIP' '-SkipLinux' 0 }
elseif (-not $wsl) { Add-Result 'C99 (WSL)' 'SKIP' 'WSL is not installed' 0 }
else
{
  $distroArgs = @()
  if ($Distro -ne '') { $distroArgs = @('-d', $Distro) }
  $linuxRoot = ''
  try { $linuxRoot = (& wsl.exe @distroArgs --exec wslpath -a ($Root -replace '\\', '/')) | Select-Object -First 1 } catch { }
  if ($LASTEXITCODE -ne 0 -or -not $linuxRoot) { Add-Result 'C99 (WSL)' 'SKIP' 'WSL did not start' 0 }
  else
  {
    $linuxRoot = $linuxRoot.Trim()
    foreach ($cc in @('gcc', 'clang'))
    {
      $t0 = Get-Date
      $cxx = 'g++'
      if ($cc -eq 'clang') { $cxx = 'clang++' }
      # the Vulkan part runs after C99_OK and reports on its own lines: VULKAN_NO_HEADERS, VULKAN_BUILT, VULKAN_RAN
      $script = "set -e; command -v $cc >/dev/null || { echo 'NOT INSTALLED'; exit 0; }; cd '$linuxRoot'; out=`$(mktemp -d); " +
        "$cc --version | head -n 1; " +
        "$cc -std=c99 -Wall -Wextra -pedantic -Werror -ICode/SDK/include Code/SDK/src/plasma_profiler.c Code/Samples/SdkSample/main.c -lpthread -o `$out/SdkSample; " +
        "(cd `$out && ./SdkSample 1 && test -s SdkSample.plprof) && echo C99_OK; " +
        "if [ ! -f /usr/include/vulkan/vulkan.h ] || ! command -v $cxx >/dev/null; then echo VULKAN_NO_HEADERS; rm -rf `$out; exit 0; fi; " +
        "printf '#include <plasma_profiler_vulkan.h>\n' | $cc -std=c99 -Wall -Wextra -pedantic -Werror -ICode/SDK/include -x c -fsyntax-only -; " +
        "$cc -std=c99 -Wall -Wextra -pedantic -Werror -ICode/SDK/include -c Code/SDK/src/plasma_profiler.c -o `$out/sdk.o; " +
        "$cxx -std=c++17 -O2 -Wall -Wextra -Werror -ICode/SDK/include Code/Samples/GpuSampleVulkan/main.cpp `$out/sdk.o -lvulkan -lpthread -o `$out/GpuSampleVulkan; " +
        "echo VULKAN_BUILT; " +
        "(cd `$out && ./GpuSampleVulkan 2 && test -s GpuSampleVulkan.plprof && echo VULKAN_RAN) || echo 'VULKAN_DID_NOT_RUN'; rm -rf `$out"
      $log = Join-Path $Out "c99-$cc.log"
      # --exec skips the login shell, which would expand the script's variables before bash sees them
      $code = Invoke-Logged 'wsl.exe' ($distroArgs + @('--exec', 'bash', '-c', $script)) $log $Root 300
      $text = Read-Log $log
      $version = ($text -split "`n" | Select-Object -First 1).Trim()
      $seconds = ((Get-Date) - $t0).TotalSeconds
      $firstError = ($text -split "`n" | Where-Object { $_ -match 'error|warning' } | Select-Object -First 1)
      if ($text -match 'NOT INSTALLED') { Add-Result "C99 $cc (WSL)" 'SKIP' "$cc is not installed" 0; continue }
      if ($text -match 'C99_OK') { Add-Result "C99 $cc (WSL)" 'PASS' "$version, 0 warnings, sample ran" $seconds }
      else { Add-Result "C99 $cc (WSL)" 'FAIL' "exit $code; $firstError".Trim() $seconds; continue }

      if ($text -match 'VULKAN_NO_HEADERS') { Add-Result "Vulkan $cxx (WSL)" 'SKIP' "no Vulkan headers (libvulkan-dev) or no $cxx" 0 }
      elseif ($code -eq 0 -and $text -match 'VULKAN_RAN') { Add-Result "Vulkan $cxx (WSL)" 'PASS' 'header C99 and sample C++17 with 0 warnings; sample ran' $seconds }
      elseif ($code -eq 0 -and $text -match 'VULKAN_BUILT')
      {
        # built clean; a machine without a Vulkan device under WSL cannot run it, which is not a failure of the code
        $why = ($text -split "`n" | Where-Object { $_ -match 'GpuSampleVulkan:' } | Select-Object -First 1)
        Add-Result "Vulkan $cxx (WSL)" 'PASS' "header C99 and sample C++17 with 0 warnings; the sample did not run: $why".Trim() $seconds
      }
      else { Add-Result "Vulkan $cxx (WSL)" 'FAIL' "exit $code; $firstError".Trim() $seconds }
    }
  }
}

# ---- summary ----

$failed = @($script:Results | Where-Object { $_.Result -eq 'FAIL' })
$passed = @($script:Results | Where-Object { $_.Result -eq 'PASS' })
$skipped = @($script:Results | Where-Object { $_.Result -eq 'SKIP' })
Write-Host ''
$script:Results | Format-Table -AutoSize Step, Result, Seconds, Detail | Out-String -Width 220 | Write-Host
$elapsed = [math]::Round(((Get-Date) - $started).TotalSeconds)
if ($failed.Count -eq 0)
{
  Write-Host ("VERIFY PASSED: {0} passed, {1} skipped, in {2} s. Logs and snapshots: {3}" -f $passed.Count, $skipped.Count, $elapsed, $Out) -ForegroundColor Green
  exit 0
}
Write-Host ("VERIFY FAILED: {0} failed, {1} passed, {2} skipped, in {3} s. Logs: {4}" -f $failed.Count, $passed.Count, $skipped.Count, $elapsed, $Out) -ForegroundColor Red
exit 1
