# After PlasmaBuild builds SdkSample, PlasmaProfilerCli and PlasmaProfilerViewer.
# Headless only. Each run owns its files, listener and producer lifetime.
param([string]$Configuration = 'Development', [switch]$Views)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root "Binaries/Windows_$Configuration"
$dir = Join-Path $root ("Output/Groups/" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $dir | Out-Null
Write-Output "Evidence $dir"
$viewer = Join-Path $bin 'PlasmaProfiler.exe'
$sample = Join-Path $bin 'SdkSample.exe'
$cli = Join-Path $bin 'plasmaprof.exe'
function Get-ViewHash([string]$name) {
    # The viewer renders the same 1440 x 900 headless layout on both paths.
    # Exclude live status, ribbon, sidebar and inspector. Compare only the tab.
    $image = [Drawing.Bitmap]::FromFile((Join-Path $dir "$name.bmp"))
    try {
        $body = $image.Clone([Drawing.Rectangle]::new(172,208,930,660),$image.PixelFormat)
        $stream = [IO.MemoryStream]::new()
        try {
            $body.Save($stream, [Drawing.Imaging.ImageFormat]::Png)
            $stream.Position = 0
            return (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash
        } finally { $body.Dispose(); $stream.Dispose() }
    } finally { $image.Dispose() }
}
function Read-SyntheticGroups([string]$name) {
    # Compare only our own short synthetic v2 files, independently of the viewer.
    $reader = [IO.BinaryReader]::new([IO.File]::OpenRead((Resolve-Path -LiteralPath $name).Path))
    $records = @{}
    try {
        if ($reader.ReadUInt32() -ne 0x46525050 -or $reader.ReadUInt32() -ne 2) { throw 'Expected v2' }
        while ($reader.BaseStream.Position -lt $reader.BaseStream.Length) {
            $type = $reader.ReadByte()
            if ($reader.ReadByte() -ne 2) { throw 'Expected packet version 2' }
            $null = $reader.ReadUInt16()
            $size = $reader.ReadUInt32()
            if ($size -gt ($reader.BaseStream.Length - $reader.BaseStream.Position)) { throw 'Truncated packet' }
            if ($type -ne 19) {
                $null = $reader.BaseStream.Seek($size, [IO.SeekOrigin]::Current)
                continue
            }
            if ($size -lt 3 -or $size -gt 1024) { throw 'Invalid group size' }
            $bytes = $reader.ReadBytes($size)
            if ($bytes[0] -ne 1) { throw 'Unexpected grammar' }
            if ($bytes[1] -eq 3) { continue } # local selection has no producer counterpart
            $key = "definition/$($bytes[2])"
            if ($bytes[1] -eq 2) { $key = "matrix/$($bytes[2])/$([BitConverter]::ToUInt64($bytes,3))" }
            elseif ($bytes[1] -ne 1) { throw 'Unexpected record' }
            $records.Add($key, [Convert]::ToBase64String($bytes))
        }
    } finally { $reader.Dispose() }
    return $records
}
function Invoke-GroupSnapshot([string]$name, [string[]]$options) {
    $log = Join-Path $dir "$name.log"
    & $viewer @options --no-settings --snapshot "$name.bmp" *> $log
    $code = $LASTEXITCODE
    $msg = Get-Content -LiteralPath $log -Raw
    Write-Host $msg
    if ($code -ne 0 -or !(Test-Path -LiteralPath "$name.bmp")) { throw "Snapshot $name failed ($code)" }
    if ($msg -notmatch 'Group (org\.example\.\w+) v(\d+) metric (\d+) row (\d+) frames (\d+)-(\d+) samples (\d+) skipped 0') {
        throw "No valid group result for $name"
    }
    return $Matches
}

Push-Location -LiteralPath $dir
try {
    $port = Get-Random -Minimum 24000 -Maximum 44000
    $log = Join-Path $dir 'producer.log'
    $arguments = if ($Views) { @('45','--views',"$port") } else { @('20','--traffic',"$port") }
    $producer = Start-Process -FilePath $sample -ArgumentList $arguments -WorkingDirectory $dir -WindowStyle Hidden -PassThru -RedirectStandardOutput $log -RedirectStandardError "$log.stderr"
    # Keep the handle alive. Windows PowerShell may otherwise return a null
    # ExitCode for a redirected Start-Process after the process has exited.
    $null = $producer.Handle
    $end = (Get-Date).AddSeconds(8)
    do {
        Start-Sleep -Milliseconds 100
        if ($producer.HasExited -or (Get-Date) -gt $end) { throw 'Synthetic producer startup failed' }
    } until ((Get-Content -LiteralPath $log -Raw) -match 'port (\d+)')
    $port = [int]$Matches[1]
    $listener = Get-NetTCPConnection -LocalPort $port -State Listen -OwningProcess $producer.Id
    if ($listener.LocalAddress -ne '127.0.0.1') { throw 'Expected owned loopback listener' }
    Write-Output "Synthetic listener $($listener.LocalAddress):$port"
    $address = "127.0.0.1:$port"
    if ($Views) {
        Add-Type -AssemblyName System.Drawing
        # Each fresh viewer must receive the full registry. Switch away from
        # the selected subject and back once to exercise per-group state.
        $cases = @(
            @{id='instances'; view=8; row=1; clicks=@('--stop-capture','--resume-capture','--click','495,409')},
            @{id='stages'; view=4; row=1; clicks=@('--click','300,676','--click','70,603','--click','70,635')},
            @{id='categories'; view=16; row=2; clicks=@('--click','830,263','--click','300,707')},
            @{id='decisions'; view=8; row=1; clicks=@('--click','690,440')}
        )
        $lastFrame = 0
        foreach ($case in $cases) {
            $id = $case.id
            if ($producer.HasExited) { throw 'Producer stopped before reconnect' }
            $null = Get-NetTCPConnection -LocalPort $port -State Listen -OwningProcess $producer.Id
            $options = @('--connect',$address,'--wait','1300','--group',"org.example.$id",'--select','4-12') +
                $case.clicks + @('--mouse','0,0','--save-snapshot-capture',"$id.plprof")
            $live = Invoke-GroupSnapshot $id $options
            if ($live[1] -ne "org.example.$id" -or [int]$live[4] -ne $case.row -or
                [long]$live[5] -le $lastFrame -or [int]$live[7] -lt 20 -or
                (Get-Content "$id.log" -Raw) -notmatch "Presentation $($case.view) at frame") {
                throw "Unexpected live selection for $id"
            }
            if ($id -eq 'categories' -and $live[3] -ne '1') { throw 'Direction selection failed' }
            if ($id -eq 'decisions' -and ([long]$live[6] - [long]$live[5]) -ne 23) { throw 'Expected a full 24-frame run' }
            $case.live = $live
            $lastFrame = [long]$live[6]
            Start-Sleep -Milliseconds 250
        }
        if (!$producer.WaitForExit(50000)) { throw 'Synthetic producer still running' }
        $producer.WaitForExit()
        if (($null -ne $producer.ExitCode -and $producer.ExitCode -ne 0) -or
            (Get-Content $log -Raw) -notmatch 'Wrote SdkSample\.plprof \((\d+) frames\)') { throw 'Fixture failed' }
        $frames = [int]$Matches[1]
        $source = Read-SyntheticGroups 'SdkSample.plprof'
        if ($source.Count -ne 4 + 4 * $frames) { throw 'Missing fixture updates' }
        foreach ($case in $cases) {
            $id = $case.id
            $read = Invoke-GroupSnapshot "$id-replay" @("$id.plprof")
            if ($read[0] -ne $case.live[0] -or (Get-Content "$id-replay.log" -Raw) -notmatch "Presentation $($case.view) at frame") {
                throw "Lost view or selection for $id"
            }
            $hash = Get-ViewHash $id
            if ($hash -ne (Get-ViewHash "$id-replay")) { throw "Different rendered tab for $id" }
            Write-Output "$id live/replay pixels $hash"
            & $cli repack "$id.plprof" "$id-v2.plprof" v2
            if ($LASTEXITCODE) { throw "Repack failed for $id" }
            $records = Read-SyntheticGroups "$id-v2.plprof"
            foreach ($key in $records.Keys) {
                if ($source[$key] -cne $records[$key]) { throw "Mismatch for $id $key" }
            }
            foreach ($slot in 0..3) {
                if (!$records.ContainsKey("definition/$slot") -or @($records.Keys -like "matrix/$slot/*").Count -lt 20) {
                    throw "Missing records in $id slot $slot"
                }
            }
            Write-Output "$id matched 4 descriptors and $($records.Count - 4) matrices"
        }
        Write-Output 'PASS live presentations, stop, resume, reconnect, compressed replay and producer readback'
        return
    }
    $live = Invoke-GroupSnapshot 'live' @('--connect',$address,'--wait','1100','--stop-capture','--resume-capture',
        '--group','org.example.work','--select','3-10','--click','830,263','--click','300,676','--save-snapshot-capture','selected.plprof')
    if ($live[3] -ne '1' -or $live[4] -ne '1' -or ([long]$live[6] - [long]$live[5]) -ne 7 -or [int]$live[7] -lt 12) {
        throw 'Live metric, row or selected range did not match'
    }
    Start-Sleep -Milliseconds 250
    if ($producer.HasExited) { throw 'Producer stopped before reconnect' }
    $again = Invoke-GroupSnapshot 'reconnect' @('--connect',$address,'--wait','1000','--group','org.example.traffic')
    if ($again[1] -ne 'org.example.traffic' -or [int]$again[7] -lt 2 -or [long]$again[5] -le [long]$live[6]) {
        throw 'No fresh data after reconnect'
    }
    $replay = Invoke-GroupSnapshot 'replay' @('selected.plprof')
    if ($replay[0] -ne $live[0]) { throw 'Compressed model save changed group, selection or sample count' }
    if (!$producer.WaitForExit(30000)) { throw 'Producer did not finish in time' }
    $producer.WaitForExit()
    if (($null -ne $producer.ExitCode -and $producer.ExitCode -ne 0) -or
        (Get-Content -LiteralPath $log -Raw) -notmatch 'Wrote SdkSample\.plprof \((\d+) frames\)') {
        throw "Missing producer completion marker or exit code $($producer.ExitCode)"
    }
    $produced = [int]$Matches[1]
    $file = Invoke-GroupSnapshot 'direct' @('SdkSample.plprof','--group','org.example.work','--select','3-10')
    if ([int]$file[7] -ne $produced -or $produced -le [int]$live[7]) { throw 'File capture did not continue independently' }
    & $cli repack selected.plprof selected-v2.plprof v2
    if ($LASTEXITCODE) { throw 'Could not unpack the saved capture' }
    $source = Read-SyntheticGroups 'SdkSample.plprof'
    $saved = Read-SyntheticGroups 'selected-v2.plprof'
    foreach ($key in $saved.Keys) {
        if ($source[$key] -cne $saved[$key]) { throw "Readback mismatch for $key" }
    }
    if (!$saved.ContainsKey('definition/0') -or !$saved.ContainsKey('definition/1') -or
        @($saved.Keys -like 'matrix/0/*').Count -ne [int]$live[7] -or @($saved.Keys -like 'matrix/1/*').Count -lt 1) {
        throw 'Incomplete readback'
    }
    Write-Output "Matched 2 descriptors and $($saved.Count - 2) matrices byte for byte"
    Write-Output 'PASS live, stop, resume, reconnect, compressed selection replay and direct SDK file'
}
finally {
    Pop-Location
}
