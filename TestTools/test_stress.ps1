# Stress test: drive load/unload cycles using the VNewCamBackend.exe bundled in the
# version directory. All IPC only: installDriver / listCameras / attachCamera /
# detachCamera / uninstallDriver / shutdown. Phases can be toggled; each step is
# flushed to a log file (so the last action survives a BSOD).
#
# NOTE: the original test_version.ps1 had a "driver version number" hard check that
# read the installed package DriverVer from pnputil and compared it to the version
# dir INF. On this machine (Chinese locale + backend SetupCopyOEMInf behavior) pnputil
# never lists the VCamBus package, so that check always STOPs with "cannot read version".
# This script drops the version-number check and keeps only a [hash + RUNNING] safety
# gate: it confirms the actually-loaded VCamBus.sys hash equals the version-dir sys and
# the service is RUNNING, to avoid loading a wrong build (which can BSOD). No version
# number cross-comparison.
param(
  [string]$VerName,                                   # version dir name, e.g. VNewCam-0-25836538
  [int]$Rounds = 40,                                  # load/unload rounds
  [int]$GapMs = 400,                                  # gap after unload before next load (300~500ms)
  [int]$HoldMs = 500,                                 # how long a camera stays "loaded" (visible in DM)
  [string]$TestRoot = "D:\Project\QVDeviceWorkSpace\Test",
  [int]$CmdTimeoutMs = 60000,                         # single command timeout (over => frozen/kernel hang)
  [switch]$NoLoad,                                    # skip camera load/unload (only install/uninstall driver)
  [switch]$NoUninstall,                               # skip driver uninstall (only camera load/unload)
  [switch]$NoClean                                    # do NOT clean historical VCamBus packages before install
)

$ErrorActionPreference = 'Continue'
$VerDir = Join-Path $TestRoot $VerName
$Exe    = Join-Path $VerDir "VNewCamBackend.exe"
if (-not (Test-Path $Exe)) { Write-Host "ERROR: cannot find $Exe"; exit 2 }

# On-disk log: each line flushed immediately, so last step is visible after a BSOD.
$logFile = Join-Path $TestRoot ("test_$VerName.log")
$logSW = [System.IO.StreamWriter]::new($logFile, $false)
function Log($msg) {
  Write-Host $msg
  $logSW.WriteLine($msg); $logSW.Flush()
}
Log ("[$(Get-Date -Format HH:mm:ss)] === START $VerName (NoLoad=$NoLoad NoUninstall=$NoUninstall Rounds=$Rounds) ===")

# Kill any leftover backend (single-instance mutex)
Get-Process VNewCamBackend -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500

function Send-Ipc {
  param([string]$Cmd, [int]$Id, [hashtable]$Params = @{})
  $pipe = $null
  try {
    $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(
      '.', 'VNewCamBackend',
      [System.IO.Pipes.PipeDirection]::InOut,
      [System.IO.Pipes.PipeOptions]::Asynchronous)
    $pipe.Connect(3000)
    $sw = New-Object System.IO.StreamWriter($pipe); $sw.AutoFlush = $true
    $sr = New-Object System.IO.StreamReader($pipe)
    $req = [ordered]@{ cmd = $Cmd; id = $Id }
    if ($Params.Count) { $req.params = $Params }
    $sw.WriteLine(($req | ConvertTo-Json -Compress)); $sw.Flush()
    $deadline = [DateTime]::UtcNow.AddMilliseconds($CmdTimeoutMs)
    while ($true) {
      $remain = [int]($deadline - [DateTime]::UtcNow).TotalMilliseconds
      if ($remain -le 0) { return @{ ok = $false; error = 'TIMEOUT' } }
      $t = $sr.ReadLineAsync()
      if (-not $t.Wait($remain)) { return @{ ok = $false; error = 'TIMEOUT' } }
      $line = $t.Result
      if ([string]::IsNullOrWhiteSpace($line)) { continue }
      try { $o = $line | ConvertFrom-Json } catch { continue }
      if ($o.evt) { continue }
      if ($o.id -eq $Id) {
        $realOk = $false
        if ($o.PSObject.Properties['ok']) { $realOk = [bool]$o.ok }
        $err = ''
        if ($o.PSObject.Properties['error']) { $err = [string]$o.error }
        return @{ ok = $realOk; obj = $o; error = $err }
      }
    }
  } catch {
    return @{ ok = $false; error = ("EX:" + $_.Exception.Message) }
  } finally {
    if ($pipe) { try { $pipe.Close() } catch {} }
  }
}

# On early exit, the driver is installed -- leaving it would dirty the machine (service
# stays up, next run fails until reboot). So all such exits go through here: uninstall
# then shutdown.
function Abort-Clean([int]$Code, [string]$Msg) {
  Log $Msg
  Log "    cleaning up: uninstall driver and shutdown backend to avoid dirty state"
  try { Send-Ipc 'uninstallDriver' 98 @{ driver = 'vcambus' } | Out-Null } catch {}
  try { Send-Ipc 'shutdown' 99 | Out-Null } catch {}
  Start-Sleep -Milliseconds 500
  $logSW.Close()
  exit $Code
}

function Start-Backend {
  Start-Process -FilePath $Exe -WorkingDirectory $VerDir -WindowStyle Hidden
  for ($i = 0; $i -lt 40; $i++) {
    $r = Send-Ipc 'ping' 999
    if ($r.ok) { return $r.obj.result.version }
    Start-Sleep -Milliseconds 250
  }
  return $null
}

# Resolve a service ImagePath to a real file path (strip \SystemRoot and \??\ prefixes)
function Resolve-DriverPath([string]$raw) {
  if (-not $raw) { return $null }
  $p = $raw -replace '\\SystemRoot', $env:SystemRoot
  if ($p -match '^\\??\\') { $p = $p.Substring(4) }
  if (-not [System.IO.Path]::IsPathRooted($p)) { $p = Join-Path $env:SystemRoot ("System32\drivers\$p") }
  return $p
}
function Get-FileSha256([string]$path) {
  if (-not (Test-Path $path)) { return $null }
  return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
}

# Verify the loaded driver equals the version-dir driver (same hash + RUNNING).
# This is the safety gate against loading a wrong build (BSOD); no version number used.
function Verify-DriverVersion {
  $localPath  = Join-Path $VerDir "drivers\vcambus\VCamBus.sys"
  $localHash  = Get-FileSha256 $localPath
  $ip         = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\VCamBus" -ErrorAction SilentlyContinue).ImagePath
  $loadedPath = Resolve-DriverPath $ip
  $loadedHash = Get-FileSha256 $loadedPath
  $sc         = & sc.exe query VCamBus 2>&1 | Out-String
  $running    = $sc -match 'STATE\s*:\s*\d+\s*RUNNING'
  $scState    = ($sc -split "`n" | Where-Object { $_ -match 'STATE' } | Select-Object -First 1) -replace '\s+', ' '
  $match      = ($loadedHash -and $localHash -and $loadedHash -eq $localHash)
  return @{ ok = ($running -and $match); running = $running; match = $match;
            loadedPath = $loadedPath; loadedHash = $loadedHash;
            localPath = $localPath; localHash = $localHash; scState = $scState.Trim() }
}

# Parse pnputil /enum-drivers output into "blocks" (one block per driver package).
# Take stdout only, force string, trim trailing \r, split on blank lines; do NOT rely on
# any label language (Chinese "Published Name:" vs English "Published Name:"), match by
# value (oemXX.inf) later.
function Get-PnputilBlocks {
  $pnp = Join-Path $env:SystemRoot 'System32\pnputil.exe'
  $raw   = & $pnp /enum-drivers 2>$null
  $lines = @($raw) | ForEach-Object { $_.ToString().TrimEnd("`r").Trim() } | Where-Object { $_ -ne '' }
  $blocks = @(); $cur = @()
  foreach ($ln in $lines) {
    if ($ln -eq '') { if ($cur.Count) { $blocks += ,@($cur); $cur = @() } }
    else { $cur += $ln }
  }
  if ($cur.Count) { $blocks += ,@($cur) }
  return $blocks
}

# Delete all registered VCamBus driver packages to avoid version pollution when
# different builds share root\VCamBus (a previous build's sys locked in
# system32\drivers prevents a new install from overwriting it).
function Clean-VCamBus {
  Log "PHASE clean (delete all registered VCamBus driver packages to avoid version pollution)"
  # Language-independent: locate by value -- block contains "vcambus.inf" => target
  # package; the oemXX.inf in that block is its published name (/delete-driver wants it).
  $blocks = Get-PnputilBlocks
  $vcamPkgs = @()
  foreach ($blk in $blocks) {
    if (-not ($blk | Where-Object { $_ -match '(?i)vcambus\.inf\s*$' })) { continue }
    $pn = $blk | Where-Object { $_ -match '(?i)\boem\d+\.inf\b' } | Select-Object -First 1
    if ($pn -and $pn -match '(oem\d+\.inf)') { $vcamPkgs += $Matches[1] }
  }
  $removed = 0
  foreach ($pn in $vcamPkgs) {
    Log ("    delete driver package: $pn")
    & pnputil.exe /delete-driver $pn /uninstall /force 2>$null | Out-Null
    $removed++
  }
  if ($removed -eq 0) { Log "    no registered VCamBus package" }
  & sc.exe stop VCamBus 2>$null | Out-Null
  Start-Sleep -Milliseconds 1500
}

$t0 = Get-Date
$ver = Start-Backend
if (-not $ver) { Log "FAIL: backend not started / pipe cannot connect"; $logSW.Close(); exit 3 }
Log ("    backend version: " + $ver)

if (-not $NoClean) { Clean-VCamBus } else { Log "PHASE skip clean (NoClean)" }

Log "PHASE installDriver"
$r = Send-Ipc 'installDriver' 1 @{ driver = 'vcambus' }
if (-not $r.ok) { Log ("FAIL: installDriver " + $r.error); Send-Ipc 'shutdown' 99; $logSW.Close(); exit 4 }
Log "    driver install: OK"

# Key check: confirm the actually-loaded driver hash equals the version-dir driver and
# it is RUNNING. Loading a wrong build straight into load/unload can easily BSOD.
Log "PHASE verify driver (hash + running state)"
$v = Verify-DriverVersion
Log ("    sc query VCamBus: " + $(if ($v.scState) { $v.scState } else { 'service not present' }))
Log ("    loaded driver: " + $(if ($v.loadedPath) { $v.loadedPath } else { '(unknown)' }))
Log ("      hash: " + $(if ($v.loadedHash) { $v.loadedHash } else { '(none)' }))
Log ("    version-dir driver: " + $v.localPath)
Log ("      hash: " + $(if ($v.localHash) { $v.localHash } else { '(none)' }))
Log ("    running: $(if ($v.running) { 'RUNNING' } else { 'not running' }) | hash match: $(if ($v.match) { 'yes' } else { 'no' })")

if (-not $v.ok) {
  Abort-Clean 8 "FAIL: driver not running correctly or does not match test build (skip load/unload to avoid BSOD)"
}
Log "    driver check passed (loaded == version-dir, and RUNNING)"

$r = Send-Ipc 'listCameras' 2
$cams = @()
if ($r.ok -and $r.obj.result -and $r.obj.result.PSObject.Properties['cameras']) {
  $cams = @($r.obj.result.cameras)
}
Log ("    configured cameras: " + ($cams.Count))
if (-not $NoLoad -and $cams.Count -eq 0) { Log "FAIL: no camera to load (config issue)"; Send-Ipc 'shutdown' 99; $logSW.Close(); exit 5 }
foreach ($c in $cams) { Log ("      - [type=$($c.type)] id=$($c.id) name=$($c.name)") }

$frozen = $false
$firstFail = $null

if (-not $NoLoad) {
  Log "PHASE load/unload start"
  for ($round = 1; $round -le $Rounds; $round++) {
    foreach ($c in $cams) {
      $ra = Send-Ipc 'attachCamera' (1000 + $round) @{ id = $c.id }
      if (-not $ra.ok) { $frozen = $true; $firstFail = "round $round load $($c.id) : $($ra.error)"; break }
    }
    if ($frozen) { break }
    $chk = Send-Ipc 'listCameras' (3000 + $round)
    if ($chk.ok -and $chk.obj.result -and $chk.obj.result.PSObject.Properties['cameras']) {
      $attached = (@($chk.obj.result.cameras) | ForEach-Object { "$($_.id)=$($_.status)" }) -join ' '
      Log ("      round $round loaded: $attached")
    }
    Start-Sleep -Milliseconds $HoldMs
    foreach ($c in $cams) {
      $rd = Send-Ipc 'detachCamera' (2000 + $round) @{ id = $c.id }
      if (-not $rd.ok) { $frozen = $true; $firstFail = "round $round unload $($c.id) : $($rd.error)"; break }
    }
    if ($frozen) { break }
    Start-Sleep -Milliseconds $GapMs
    Log ("    round $round done: load $($cams.Count) / unload $($cams.Count) OK")
  }
  if (-not $frozen) { Log ("    finished $Rounds rounds, no freeze") }
}

$uninstalled = $true
$serviceGone = $true
if (-not $NoUninstall) {
  Log "PHASE uninstallDriver"
  $r = Send-Ipc 'uninstallDriver' 3 @{ driver = 'vcambus' }
  $uninstalled = $r.ok
  Log ("    driver uninstall: " + $(if ($uninstalled) { 'OK' } else { 'FAIL ' + $r.error }))
  # uninstall returning OK does NOT mean the driver is gone. PnP teardown (last device
  # object removed, SCM marks service stopped) is async: in practice the driver
  # disappears 1~3s after uninstallDriver returns. Polling up to 60s and logging the
  # actual wait.
  # uninstall returning OK does NOT mean the driver is gone. PnP teardown (last device
  # object removed, SCM marks service stopped) is async: in practice the driver
  # disappears 1~3s after uninstallDriver returns. Poll up to 60s.
  # IMPORTANT: detect "gone" via Get-Service, NOT by matching sc.exe text -- sc.exe's
  # error string is localized (Chinese on zh-CN), so English text matching never matches
  # and the loop runs the full 60s. Get-Service returns $null when the service is gone,
  # independent of OS language.
  Log "PHASE sc query (wait for VCamBus to disappear, up to 60s)"
  $upWaitSec = 0
  $svc = $null
  while ($upWaitSec -lt 60) {
    $svc = Get-Service VCamBus -ErrorAction SilentlyContinue
    if (-not $svc) { break }
    if ($upWaitSec -eq 0 -or ($upWaitSec % 5) -eq 0) {
      Log ("    VCamBus still present, waited ${upWaitSec}s...")
    }
    Start-Sleep -Milliseconds 1000
    $upWaitSec++
  }
  if (-not $svc) {
    $serviceGone = $true
    Log ("    sc query VCamBus: not present (clean, waited ${upWaitSec}s)")
  } else {
    $serviceGone = $false
    $sc = & sc.exe query VCamBus 2>&1 | Out-String
    $stateLine = ($sc -split "`n" | Where-Object { $_ -match 'STATE' } | Select-Object -First 1)
    $stateText = if ($stateLine) { ($stateLine -replace '\s+', ' ').Trim() } else { '(no STATE line)' }
    Log ("    sc query VCamBus: still present -> $stateText")
    Log "STOP: VCamBus still present after uninstall (60s wait) -> this build is broken, stop (machine dirty, reboot needed)"
  }
} else {
  Log "PHASE skip uninstallDriver (NoUninstall)"
}

Log "PHASE shutdown"
Send-Ipc 'shutdown' 4 | Out-Null
Start-Sleep -Milliseconds 500
if (-not (Get-Process VNewCamBackend -ErrorAction SilentlyContinue)) { Log "    backend exited: OK" }

$dt = [int]((Get-Date) - $t0).TotalSeconds
$conc = if ($frozen) { "frozen -> $firstFail" }
        elseif (-not $uninstalled) { "residual (driver uninstall failed)" }
        elseif (-not $serviceGone) { "residual (VCamBus service still present)" }
        else { "passed (${dt}s)" }
Log ("=== $VerName conclusion: $conc ===")
$logSW.Close()
if ($frozen) { exit 1 }
if (-not $uninstalled) { exit 6 }
if (-not $serviceGone) { exit 7 }
exit 0
