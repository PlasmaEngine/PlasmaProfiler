<#
.SYNOPSIS
  Builds and checks Plasma Profiler on this machine, in place of hosted CI, and prints one pass/fail summary.

.DESCRIPTION
  1. Builds every target with PlasmaBuild, one at a time, and reads each build log for the result.
  2. Runs CaptureTest.
  3. Runs SdkSample for a few seconds and checks the capture it writes.
  4. Runs every plasmaprof command on that capture.
  5. Takes a viewer --snapshot of every page of that capture, and of the demo's Compare page.
  6. Connects the viewer to a running SdkSample, stops the capture and checks that the application stops sending.
  7. Compiles the SDK and the sample with gcc and clang at -std=c99 -Wall -Wextra -pedantic -Werror under WSL and runs
     the sample there (skipped when WSL or a compiler is missing).

  Logs, captures and snapshots go to Output/Verify. The exit code is 0 only when no step failed.

.PARAMETER PlasmaBuild
  Path to plasmabuild.exe. Default: plasmabuild on PATH, else %LOCALAPPDATA%\Programs\PlasmaBuild\plasmabuild.exe.

.PARAMETER BuildWrapper
  Optional script that serialises builds on a shared machine. It is called as
  powershell -NoProfile -File <BuildWrapper> -Exe <PlasmaBuild> build <Target>.

.PARAMETER SkipBuild
  Use the binaries already in Binaries/Windows_Development.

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
  [switch]$SkipBuild,
  [switch]$SkipLinux,
  [string]$Distro = ""
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$Bin = Join-Path $Root 'Binaries\Windows_Development'
$Out = Join-Path $Root 'Output\Verify'
$Run = Join-Path $Out 'run'
$Targets = @('PlasmaProfilerSdk', 'PlasmaProfilerCapture', 'PlasmaProfilerCli', 'SdkSample', 'CaptureTest', 'PlasmaProfilerViewer')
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
      if ($BuildWrapper -ne '') { $code = Invoke-Logged 'powershell.exe' @('-NoProfile', '-File', $BuildWrapper, '-Exe', $pb, 'build', $target) $log $Root 3600 }
      else { $code = Invoke-Logged $pb @('build', $target) $log $Root 3600 }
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

# ---- 4. plasmaprof ----

$cli = Join-Path $Bin 'plasmaprof.exe'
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

# ---- 5. viewer snapshots ----

$viewer = Join-Path $Bin 'PlasmaProfiler.exe'
$shots = @()
for ($page = 0; $page -lt $PageNames.Count; ++$page)
{
  $shots += @{ Name = "page $page $($PageNames[$page])"; Args = @('SdkSample.plprof', '--page', "$page", '--snapshot', "page-$page.bmp"); File = "page-$page.bmp" }
}
$shots += @{ Name = 'demo compare'; Args = @('--demo', '--page', '9', '--compare-demo', '--snapshot', 'demo-compare.bmp'); File = 'demo-compare.bmp' }
foreach ($s in $shots)
{
  $t0 = Get-Date
  $code = Invoke-Logged $viewer $s.Args (Join-Path $Out "viewer-$($s.File).log") $Run 120
  $file = Join-Path $Run $s.File
  if ($code -eq 0 -and (Test-Path $file) -and (Get-Item $file).Length -gt 0) { Add-Result "viewer $($s.Name)" 'PASS' $s.File ((Get-Date) - $t0).TotalSeconds }
  else { Add-Result "viewer $($s.Name)" 'FAIL' "exit $code" ((Get-Date) - $t0).TotalSeconds }
}

# ---- 6. live: Stop capture stops the application from sending ----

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

# ---- 7. strict C99 under WSL ----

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
      $script = "set -e; command -v $cc >/dev/null || { echo 'NOT INSTALLED'; exit 0; }; cd '$linuxRoot'; out=`$(mktemp -d); " +
        "$cc --version | head -n 1; " +
        "$cc -std=c99 -Wall -Wextra -pedantic -Werror -ICode/SDK/include Code/SDK/src/plasma_profiler.c Code/Samples/SdkSample/main.c -lpthread -o `$out/SdkSample; " +
        "cd `$out && ./SdkSample 1 && test -s SdkSample.plprof && echo C99_OK; rm -rf `$out"
      $log = Join-Path $Out "c99-$cc.log"
      # --exec skips the login shell, which would expand the script's variables before bash sees them
      $code = Invoke-Logged 'wsl.exe' ($distroArgs + @('--exec', 'bash', '-c', $script)) $log $Root 300
      $text = Read-Log $log
      $version = ($text -split "`n" | Select-Object -First 1).Trim()
      if ($text -match 'NOT INSTALLED') { Add-Result "C99 $cc (WSL)" 'SKIP' "$cc is not installed" 0 }
      elseif ($code -eq 0 -and $text -match 'C99_OK') { Add-Result "C99 $cc (WSL)" 'PASS' "$version, 0 warnings, sample ran" ((Get-Date) - $t0).TotalSeconds }
      else
      {
        $firstError = ($text -split "`n" | Where-Object { $_ -match 'error|warning' } | Select-Object -First 1)
        Add-Result "C99 $cc (WSL)" 'FAIL' "exit $code; $firstError".Trim() ((Get-Date) - $t0).TotalSeconds
      }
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
