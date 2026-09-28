# 全面压测：驱动装卸 × 摄像头挂卸。
#
# 与 test_version.ps1 的区别：
#   1) 驱动装卸也做成【多轮】（原脚本只在最后卸一次）—— 才能复现"第 N 轮卸载时服务仍 running"
#   2) 每轮做健康检查：服务状态、设备节点数、本轮耗时
#   3) 失败时自动抓快照（sc query / 设备列表 / 非分页池），而不是直接中止
#   4) 结束输出汇总报告（成功轮次、失败轮次与失败类型）
#
# 用法：
#   .\stress_full.ps1 -DriverRounds 3 -CameraRounds 20
#   .\stress_full.ps1 -BackendDir 'D:\Project\QVDevice\RunFiles\Debug' -DriverRounds 5 -CameraRounds 40

param(
  [string]$BackendDir = 'D:\Project\QVDevice\RunFiles\Debug',
  [int]$DriverRounds = 3,        # 驱动"安装→挂卸→卸载"的轮数
  [int]$CameraRounds = 20,       # 每个驱动轮次内，摄像头挂卸的轮数
  [int]$GapMs = 400,             # 卸载摄像头后、下一轮加载前的间隔
  [int]$HoldMs = 500,            # 摄像头保持"已加载"的时间
  [int]$CmdTimeoutMs = 60000,    # 单条 IPC 超时（超过判定卡死）
  [switch]$NoClean               # 装驱动前不清理历史 VCamBus 驱动包
)

$ErrorActionPreference = 'Continue'
$Exe = Join-Path $BackendDir 'VNewCamBackend.exe'
$Sys = Join-Path $BackendDir 'drivers\vcambus\VCamBus.sys'
if (-not (Test-Path $Exe)) { Write-Host "ERROR: 找不到 $Exe（用 -BackendDir 指定）"; exit 2 }
if (-not (Test-Path $Sys)) { Write-Host "ERROR: 找不到 $Sys（版本目录需含 drivers\vcambus\）"; exit 2 }

# ---- 日志：每行立即 flush，蓝屏后仍能看到最后卡在哪 ----
$stamp   = Get-Date -Format 'yyyyMMdd_HHmmss'
$logFile = Join-Path $BackendDir "stress_$stamp.log"
$logSW   = [System.IO.StreamWriter]::new($logFile, $false)
function Log($msg) {
  $line = "[$(Get-Date -Format HH:mm:ss)] $msg"
  Write-Host $line
  $logSW.WriteLine($line); $logSW.Flush()
}
Log "=== 压测开始：驱动 $DriverRounds 轮 × 摄像头 $CameraRounds 轮 ==="
Log "    后端: $Exe"
Log "    驱动: $Sys"

# ---- IPC ----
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

# ---- 环境检查 ----
function Get-SvcState {
  $sc = & sc.exe query VCamBus 2>&1 | Out-String
  if ($sc -match 'does not exist') { return 'GONE' }
  if ($sc -match 'STATE\s*:\s*\d+\s*STOPPED')        { return 'STOPPED' }
  if ($sc -match 'STATE\s*:\s*\d+\s*RUNNING')        { return 'RUNNING' }
  if ($sc -match 'STATE\s*:\s*\d+\s*STOP_PENDING')   { return 'STOP_PENDING' }
  if ($sc -match 'STATE\s*:\s*\d+\s*START_PENDING')  { return 'START_PENDING' }
  return 'UNKNOWN'
}
function Get-DevCount {
  return (@(Get-PnpDevice -ErrorAction SilentlyContinue |
           Where-Object { $_.InstanceId -match 'VID_BB10|VCamBus' })).Count
}
function Get-NonPagedPoolMB {
  $c = Get-CimInstance Win32_PerfRawData_PerfOS_Memory -ErrorAction SilentlyContinue
  if ($c -and $c.PoolNonpagedBytes) { return [int]($c.PoolNonpagedBytes / 1MB) }
  return -1
}
# 失败快照：把当时的关键状态全部落盘，便于事后定位
function Write-Snapshot([string]$reason) {
  Log "---- 快照($reason) ----"
  Log ("    sc query VCamBus = " + (Get-SvcState))
  Log ("    设备节点数 = " + (Get-DevCount))
  $pool = Get-NonPagedPoolMB
  if ($pool -ge 0) { Log "    非分页池 = ${pool} MB" }
  $sc = & sc.exe query VCamBus 2>&1 | Out-String
  foreach ($l in ($sc -split "`n")) { if ($l -match 'STATE|TYPE|WIN32_EXIT') { Log ("    sc: " + ($l -replace '\s+',' ').Trim()) } }
  Log "---- 快照结束 ----"
}

function Start-Backend {
  Get-Process VNewCamBackend -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
  Start-Sleep -Milliseconds 500
  Start-Process -FilePath $Exe -WorkingDirectory $BackendDir -WindowStyle Hidden
  for ($i = 0; $i -lt 40; $i++) {
    $r = Send-Ipc 'ping' 999
    if ($r.ok) { return $r.obj.result.version }
    Start-Sleep -Milliseconds 250
  }
  return $null
}

function Clean-VCamBus {
  Log "  清理历史 VCamBus 驱动包"
  $out = & pnputil.exe /enum-drivers 2>&1
  foreach ($b in (($out -join "`n") -split "`n`n")) {
    if ($b -match 'vcambus' -and $b -match 'Published Name:\s*(\S+\.inf)') {
      & pnputil.exe /delete-driver $Matches[1] /uninstall /force 2>&1 | Out-Null
      Log ("    删除: " + $Matches[1])
    }
  }
  & sc.exe stop VCamBus 2>&1 | Out-Null
  Start-Sleep -Milliseconds 1500
}

# ---- 主流程 ----
$ver = Start-Backend
if (-not $ver) { Log "FAIL: 后端未启动/管道连不上"; $logSW.Close(); exit 3 }
Log "    后端版本: $ver"

if (-not $NoClean) { Clean-VCamBus }

$failCount = 0
$failList  = @()
$basePool  = Get-NonPagedPoolMB
Log "    起始非分页池: ${basePool} MB"

for ($d = 1; $d -le $DriverRounds; $d++) {
  Log "======== 驱动轮次 $d / $DriverRounds ========"

  # 装驱动
  $r = Send-Ipc 'installDriver' (10000 + $d) @{ driver = 'vcambus' }
  if (-not $r.ok) {
    $failCount++; $failList += "驱动轮次${d}: installDriver 失败($($r.error))"
    Write-Snapshot "installDriver 失败"; break
  }
  Start-Sleep -Milliseconds 800
  $svc = Get-SvcState
  Log "    安装驱动: OK, 服务=$svc"

  # 取摄像头列表
  $r = Send-Ipc 'listCameras' (20000 + $d)
  $cams = @()
  if ($r.ok -and $r.obj.result -and $r.obj.result.PSObject.Properties['cameras']) {
    $cams = @($r.obj.result.cameras)
  }
  if ($cams.Count -eq 0) {
    $failCount++; $failList += "驱动轮次${d}: 无摄像头配置"
    Write-Snapshot "无摄像头"; break
  }
  Log "    摄像头: $($cams.Count) 个"

  # 摄像头挂卸
  $camFail = $null
  for ($c = 1; $c -le $CameraRounds; $c++) {
    $t1 = Get-Date
    foreach ($cam in $cams) {
      $ra = Send-Ipc 'attachCamera' (30000 + $d * 1000 + $c) @{ id = $cam.id }
      if (-not $ra.ok) { $camFail = "第${c}轮 attach($($cam.id)): $($ra.error)"; break }
    }
    if ($camFail) { break }
    Start-Sleep -Milliseconds $HoldMs
    foreach ($cam in $cams) {
      $rd = Send-Ipc 'detachCamera' (40000 + $d * 1000 + $c) @{ id = $cam.id }
      if (-not $rd.ok) { $camFail = "第${c}轮 detach($($cam.id)): $($rd.error)"; break }
    }
    if ($camFail) { break }
    Start-Sleep -Milliseconds $GapMs

    if ($c % 5 -eq 0 -or $c -eq $CameraRounds) {
      $ms = [int]((Get-Date) - $t1).TotalMilliseconds
      Log "      摄像头第 $c 轮 OK（本轮 ${ms}ms, 服务=$(Get-SvcState), 设备=$(Get-DevCount)）"
    }
  }
  if ($camFail) {
    $failCount++; $failList += "驱动轮次${d}: $camFail"
    Write-Snapshot "摄像头挂卸失败"
    break
  }
  Log "    摄像头挂卸 $CameraRounds 轮: 全部通过"

  # 卸驱动 —— 这里是重点检查项
  $t2 = Get-Date
  $r = Send-Ipc 'uninstallDriver' (50000 + $d) @{ driver = 'vcambus' }
  Start-Sleep -Milliseconds 1500
  $svcAfter = Get-SvcState
  $ms = [int]((Get-Date) - $t2).TotalMilliseconds
  Log "    卸载驱动: $(if ($r.ok) { 'IPC OK' } else { 'IPC FAIL ' + $r.error }) | 之后服务=$svcAfter | ${ms}ms"

  if ($svcAfter -eq 'RUNNING' -or $svcAfter -eq 'STOP_PENDING') {
    $failCount++; $failList += "驱动轮次${d}: 卸载后服务仍为 $svcAfter（这是要找的故障）"
    Write-Snapshot "卸载后服务未停止"
    break
  }
  Log "    驱动轮次 $d 完成"
}

$poolEnd = Get-NonPagedPoolMB
Log "======== 汇总 ========"
Log "    驱动轮次: $DriverRounds × 摄像头 $CameraRounds 轮"
Log "    失败次数: $failCount"
foreach ($f in $failList) { Log "      - $f" }
Log "    非分页池: 起始 ${basePool} MB -> 结束 ${poolEnd} MB（增长 $(if ($basePool -ge 0 -and $poolEnd -ge 0) { $poolEnd - $basePool } else { '未知' }) MB）"
if ($failCount -eq 0) { Log "结论: 通过" } else { Log "结论: 有问题" }

Send-Ipc 'shutdown' 99 | Out-Null
Start-Sleep -Milliseconds 500
$logSW.Close()
if ($failCount -eq 0) { exit 0 } else { exit 1 }
