# 用版本目录自带的 VNewCamBackend.exe 跑加载/卸载压测。
# 全程只发 IPC：installDriver / listCameras / attachCamera / detachCamera /
# uninstallDriver / shutdown。阶段可独立开关，每步落盘日志（蓝屏后可查最后卡点）。
param(
  [string]$VerName,                                   # 版本目录名，如 VNewCam-0-25836538
  [int]$Rounds = 40,                                  # 加载/卸载轮数
  [int]$GapMs = 400,                                  # 卸载后~下一轮加载前 的间隔（300~500ms）
  [int]$HoldMs = 500,                                 # 摄像头保持“已加载”状态的时间（此期间出现在设备管理器）
  [string]$TestRoot = "D:\Project\QVDeviceWorkSpace\Test",
  [int]$CmdTimeoutMs = 60000,                         # 单条命令超时（超过即判定卡死/内核卡）
  [switch]$NoLoad,                                    # 跳过摄像头加载/卸载（只测装/卸驱动）
  [switch]$NoUninstall,                               # 跳过卸载驱动（只测摄像头加载/卸载）
  [switch]$NoClean                                    # 装驱动前不清理历史 VCamBus 包（默认会清理）
)

$ErrorActionPreference = 'Continue'
$VerDir = Join-Path $TestRoot $VerName
$Exe    = Join-Path $VerDir "VNewCamBackend.exe"
if (-not (Test-Path $Exe)) { Write-Host "ERROR: 找不到 $Exe"; exit 2 }

# 落盘日志：每行立即 flush，蓝屏重启后仍能看到最后执行到哪
$logFile = Join-Path $TestRoot ("test_$VerName.log")
$logSW = [System.IO.StreamWriter]::new($logFile, $false)
function Log($msg) {
  Write-Host $msg
  $logSW.WriteLine($msg); $logSW.Flush()
}
Log ("[$(Get-Date -Format HH:mm:ss)] === START $VerName (NoLoad=$NoLoad NoUninstall=$NoUninstall Rounds=$Rounds) ===")

# 杀掉可能残留的后台（单实例 mutex）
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

# 【早退也要留干净现场】
# 校验失败就退出时，驱动是"已安装"状态 —— 不卸掉会把机器留在脏状态（服务还在、
# 下次跑不了，只能重启）。所以这类退出统一走这里：先卸载驱动再关后台。
function Abort-Clean([int]$Code, [string]$Msg) {
  Log $Msg
  Log "    清理中：卸载驱动并关闭后台，避免把机器留在脏状态"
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

# 解析服务 ImagePath 为真实文件路径（处理 \SystemRoot 与 \??\ 前缀）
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

# 校验“正在加载的驱动”是否等于“当前版本目录里的驱动”
# 读 INF 里的 DriverVer（形如 DriverVer = 09/25/2026,1.0.21.0）-> 只取版本号
function Get-InfDriverVer([string]$infPath) {
  if (-not (Test-Path -LiteralPath $infPath)) { return $null }
  foreach ($line in Get-Content -LiteralPath $infPath) {
    if ($line -match 'DriverVer\s*=\s*([0-9/]+)\s*,\s*([0-9][0-9.]*)') { return $Matches[2] }
  }
  return $null
}
# 把 pnputil /enum-drivers 输出解析成"块"数组（每块一个驱动包）。
# 约定：只取 stdout（丢 stderr）、强转 string、去末尾 \r、Trim 后按空行切块。
# 不依赖任何标签语言（中文是「原始名称:」，英文是 "Original Name:"），
# 后续一律靠【值】匹配（vcambus.inf / oemXX.inf / 日期+版本号）。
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

# 查 pnputil 里【已安装】驱动包的版本。
# ⚠️ 不按 "Original Name:"/"Driver Version:" 这类英文标签匹配 —— 中文系统下
# pnputil 输出是「原始名称:」「驱动程序版本:」，标签匹配会失败、误判"读不到版本号"。
# 改为按【值】匹配：块内含 "$origName" 的即目标包，再取该块里 "日期 版本号" 的版本。
function Get-InstalledDriverVer([string]$origName) {
  $blocks = Get-PnputilBlocks
  $esc    = [regex]::Escape($origName)
  foreach ($blk in $blocks) {
    if (-not ($blk | Where-Object { $_ -match "(?i)$esc\s*$" })) { continue }
    # 块内唯一带 "月/日/年 版本号" 的行就是驱动版本（DriverVer）。
    # 日期分隔符兼容 / - .（不同区域短日期格式）。
    foreach ($ln in $blk) {
      if ($ln -match '(?i)\b\d{1,2}[-/.]\d{1,2}[-/.]\d{4}\s+([0-9]+(?:\.[0-9]+)*)') {
        return $Matches[1]
      }
    }
  }
  # 读不到：把原始 pnputil 输出落盘，便于排查（环境差异 / 语言 / 编码）
  try {
    $dump = Join-Path $TestRoot 'pnputil_dump.txt'
    @("=== Get-InstalledDriverVer 读不到 '$origName' @ $(Get-Date) ===",
      "PSVersion=$($PSVersionTable.PSVersion)",
      "--- raw pnputil /enum-drivers (blocks=$($blocks.Count)) ---") +
    (& (Join-Path $env:SystemRoot 'System32\pnputil.exe') /enum-drivers 2>$null |
        ForEach-Object { $_.ToString().TrimEnd("`r") }) |
      Set-Content -LiteralPath $dump -Encoding UTF8
  } catch {}
  return $null
}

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

# 删掉所有已注册的 VCamBus 驱动包，避免不同版本共用 root\VCamBus 造成的版本污染
# （之前装过 45，其 sys 锁在 system32\drivers，旧版 install 写不进去，导致一直在跑别的版本）
function Clean-VCamBus {
  Log "PHASE clean (删除所有已注册的 VCamBus 驱动包，避免版本污染)"
  # 语言无关：不按 "Published Name:"/"Original Name:" 标签匹配
  # （中文系统下是「发布名称:」/「原始名称:」，英文标签匹配会漏掉），
  # 改为按【值】在每块里定位：
  #   * 块内含 "vcambus.inf" → 这是目标包
  #   * 块内的 oemXX.inf 即其"发布名称"（/delete-driver 要的就是它）
  $blocks = Get-PnputilBlocks
  $vcamPkgs = @()
  foreach ($blk in $blocks) {
    if (-not ($blk | Where-Object { $_ -match '(?i)vcambus\.inf\s*$' })) { continue }
    $pn = $blk | Where-Object { $_ -match '(?i)\boem\d+\.inf\b' } | Select-Object -First 1
    if ($pn -and $pn -match '(oem\d+\.inf)') { $vcamPkgs += $Matches[1] }
  }
  $removed = 0
  foreach ($pn in $vcamPkgs) {
    Log ("    删除驱动包: $pn")
    & pnputil.exe /delete-driver $pn /uninstall /force 2>$null | Out-Null
    $removed++
  }
  if ($removed -eq 0) { Log "    无已注册 VCamBus 包" }
  & sc.exe stop VCamBus 2>$null | Out-Null
  Start-Sleep -Milliseconds 1500
}

$t0 = Get-Date
$ver = Start-Backend
if (-not $ver) { Log "FAIL: 后台未启动/管道连不上"; $logSW.Close(); exit 3 }
Log ("    后台版本: " + $ver)

if (-not $NoClean) { Clean-VCamBus } else { Log "PHASE skip clean (NoClean)" }

Log "PHASE installDriver"
$r = Send-Ipc 'installDriver' 1 @{ driver = 'vcambus' }
if (-not $r.ok) { Log ("FAIL: installDriver " + $r.error); Send-Ipc 'shutdown' 99; $logSW.Close(); exit 4 }
Log "    驱动安装: OK"

# 关键校验：确认“实际加载的驱动”与“当前版本目录的驱动”一致，否则测试无意义且易蓝屏
Log "PHASE verify driver version"
$v = Verify-DriverVersion
Log ("    sc query VCamBus: " + $(if ($v.scState) { $v.scState } else { '服务不存在' }))
Log ("    已加载驱动: " + $(if ($v.loadedPath) { $v.loadedPath } else { '(未知)' }))
Log ("      哈希: " + $(if ($v.loadedHash) { $v.loadedHash } else { '(无)' }))
Log ("    版本目录驱动: " + $v.localPath)
Log ("      哈希: " + $(if ($v.localHash) { $v.localHash } else { '(无)' }))
Log ("    运行状态: $(if ($v.running) { 'RUNNING' } else { '未运行' }) | 版本匹配: $(if ($v.match) { '是' } else { '否' })")

# 【版本号硬校验】哈希能证明"加载的就是这份文件"，但不能让人一眼看出测的是哪一次编译。
# 所以用 INF 的 DriverVer 做期望值，再拿 pnputil 里【已安装】驱动包的版本做实际值。
# 二者不一致说明装的还是旧/别的版本（比如只改了源码却忘了拷到版本目录），
# 这种数据没有意义 —— 立刻停，且不要往下跑，否则只会把机器状态搞乱。
$expectVer = Get-InfDriverVer (Join-Path $VerDir "drivers\vcambus\VCamBus.inf")
# 驱动包进 Driver Store 是异步的：installDriver 返回时 pnputil 可能还没把它列出来，
# 所以轮询等一会儿（最多 20 秒），别把"还没列出来"误判成"版本不对"。
$instVerWait = 0
$instVer = $null
while (-not $instVer -and $instVerWait -lt 20) {
  $instVer = Get-InstalledDriverVer 'vcambus.inf'
  if (-not $instVer) { Start-Sleep -Milliseconds 1000; $instVerWait++ }
}
Log ("    期望驱动版本(版本目录 INF DriverVer): " + $(if ($expectVer) { $expectVer } else { '(读不到 INF)' }))
Log ("    已安装驱动版本(pnputil 驱动包): " + $(if ($instVer) { $instVer } else { '(读不到)' }) + $(if ($instVerWait -gt 0) { "（等待 ${instVerWait}s）" } else { '' }))
if (-not $expectVer -or -not $instVer) {
  Abort-Clean 9 ("FAIL: 读不到驱动版本号（INF 缺失或驱动包不在），无法确认测的是哪份驱动；STOP")
}
if ($expectVer -ne $instVer) {
  Abort-Clean 9 ("FAIL: 已安装驱动版本 $instVer != 版本目录 $expectVer —— 测的不是这份驱动；STOP")
}
Log ("    版本号校验: 通过（$instVer == $expectVer）")

if (-not $v.ok) {
  Abort-Clean 8 "FAIL: 驱动未正确运行或与测试版本不符（不进入加载/卸载，避免蓝屏）"
}
Log "    驱动版本校验: 通过（已加载 == 版本目录）"

$r = Send-Ipc 'listCameras' 2
$cams = @()
if ($r.ok -and $r.obj.result -and $r.obj.result.PSObject.Properties['cameras']) {
  $cams = @($r.obj.result.cameras)
}
Log ("    已配置摄像头: " + ($cams.Count) + " 个")
if (-not $NoLoad -and $cams.Count -eq 0) { Log "FAIL: 没有可加载的摄像头(配置问题)"; Send-Ipc 'shutdown' 99; $logSW.Close(); exit 5 }
foreach ($c in $cams) { Log ("      - [type=$($c.type)] id=$($c.id) name=$($c.name)") }

$frozen = $false
$firstFail = $null

if (-not $NoLoad) {
  Log "PHASE load/unload start"
  for ($round = 1; $round -le $Rounds; $round++) {
    foreach ($c in $cams) {
      $ra = Send-Ipc 'attachCamera' (1000 + $round) @{ id = $c.id }
      if (-not $ra.ok) { $frozen = $true; $firstFail = "round $round 加载 $($c.id) : $($ra.error)"; break }
    }
    if ($frozen) { break }
    $chk = Send-Ipc 'listCameras' (3000 + $round)
    if ($chk.ok -and $chk.obj.result -and $chk.obj.result.PSObject.Properties['cameras']) {
      $attached = (@($chk.obj.result.cameras) | ForEach-Object { "$($_.id)=$($_.status)" }) -join ' '
      Log ("      round $round 已加载: $attached")
    }
    Start-Sleep -Milliseconds $HoldMs
    foreach ($c in $cams) {
      $rd = Send-Ipc 'detachCamera' (2000 + $round) @{ id = $c.id }
      if (-not $rd.ok) { $frozen = $true; $firstFail = "round $round 卸载 $($c.id) : $($rd.error)"; break }
    }
    if ($frozen) { break }
    Start-Sleep -Milliseconds $GapMs
    Log ("    第 $round 轮完: 加载 $($cams.Count) / 卸载 $($cams.Count) OK")
  }
  if (-not $frozen) { Log ("    跑完 $Rounds 轮，无卡死") }
}

$uninstalled = $true
$serviceGone = $true
if (-not $NoUninstall) {
  Log "PHASE uninstallDriver"
  $r = Send-Ipc 'uninstallDriver' 3 @{ driver = 'vcambus' }
  $uninstalled = $r.ok
  Log ("    驱动卸载: " + $(if ($uninstalled) { 'OK' } else { 'FAIL ' + $r.error }))
  # 【卸载返回 OK ≠ 驱动已卸载】PnP 收尾（最后一个设备对象删除、SCM 标记服务停止）是
  # 异步的：实测驱动会在 uninstallDriver 返回后 1~3 秒才真正消失（2026-09-25 内核转储 +
  # 驱动自写日志交叉确认）。原来固定等 1 秒就查，会把正常收尾误判成"残留"。
  # 这里轮询等待（最多 60 秒），并记录实际等待秒数。
  Log "PHASE sc query"
  $upWaitSec = 0
  $sc = ''
  while ($upWaitSec -lt 60) {
    $sc = & sc.exe query VCamBus 2>&1 | Out-String
    if ($sc -match 'does not exist' -or $sc -match '指定的服务未安装') { break }
    Start-Sleep -Milliseconds 1000
    $upWaitSec++
  }
  if ($sc -match 'does not exist' -or $sc -match '指定的服务未安装') {
    $serviceGone = $true
    Log ("    sc query VCamBus: 不存在（干净，等待 ${upWaitSec}s）")
  } else {
    $serviceGone = $false
    $state = ($sc -split "`n" | Where-Object { $_ -match 'STATE' } | Select-Object -First 1)
    Log ("    sc query VCamBus: 仍存在 -> " + ($state -replace '\s+', ' ').Trim())
    Log "STOP: 卸载驱动后 VCamBus 仍存在（等待 60 秒仍未消失）-> 该版本有问题，停止测试（机器已脏，需重启才能继续）"
  }
} else {
  Log "PHASE skip uninstallDriver (NoUninstall)"
}

Log "PHASE shutdown"
Send-Ipc 'shutdown' 4 | Out-Null
Start-Sleep -Milliseconds 500
if (-not (Get-Process VNewCamBackend -ErrorAction SilentlyContinue)) { Log "    后台已退出: OK" }

$dt = [int]((Get-Date) - $t0).TotalSeconds
$conc = if ($frozen) { "卡死 -> $firstFail" }
        elseif (-not $uninstalled) { "残留(驱动卸载失败)" }
        elseif (-not $serviceGone) { "残留(VCamBus 服务仍在)" }
        else { "通过 (${dt}s)" }
Log ("=== $VerName 结论: $conc ===")
$logSW.Close()
if ($frozen) { exit 1 }
if (-not $uninstalled) { exit 6 }
if (-not $serviceGone) { exit 7 }
exit 0
