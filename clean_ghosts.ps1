# clean_ghosts.ps1
# 清理 VCam 虚拟麦克风残留的幽灵设备：
#   1) 删除 USB\VID_BB10 的 USB 节点（虚拟麦克风/摄像头）
#   2) 重启 Windows 音频服务，冲刷掉 SWD\MMDEVAPI 孤儿音频端点（录音设备里看到的幽灵麦克风）
# 必须以管理员身份运行：右键 -> 使用 PowerShell 运行（管理员）

#Requires -RunAsAdministrator

$removed = 0
$failed  = 0

function Remove-ByPnputil($id) {
    $r = & pnputil /remove-device $id /force 2>&1
    if ($LASTEXITCODE -eq 0) { return $true }
    Write-Warning ("  FAILED: " + $id + " -> " + ($r -join ' '))
    return $false
}

# 1) USB\VID_BB10 残留节点
$usbGhosts = @(Get-PnpDevice -PresentOnly:$false | Where-Object { (-not $_.Present) -and ($_.InstanceId -like 'USB\VID_BB10*') })
Write-Output ("=== USB 残留节点: " + $usbGhosts.Count + " 个 ===")
foreach ($dev in $usbGhosts) {
    if (Remove-ByPnputil $dev.InstanceId) { Write-Output ("Removed(USB): " + $dev.InstanceId); $removed++ }
    else { $failed++ }
}

# 2) 冲刷孤儿音频端点：重启音频服务
Write-Output "=== 重启音频服务以清除孤儿麦克风端点 ==="
$cntBefore = @(Get-PnpDevice -PresentOnly:$false | Where-Object { $_.Class -eq 'AudioEndpoint' -and $_.FriendlyName -match 'VCam Virtual Mic' }).Count
Write-Output ("重启前 VCam 虚拟麦克风端点(幽灵): " + $cntBefore)
try {
    Restart-Service -Name AudioEndpointBuilder -Force -ErrorAction Stop
    Restart-Service -Name Audiosrv -Force -ErrorAction Stop
    Start-Sleep 2
    $cntAfter = @(Get-PnpDevice -PresentOnly:$false | Where-Object { $_.Class -eq 'AudioEndpoint' -and $_.FriendlyName -match 'VCam Virtual Mic' }).Count
    Write-Output ("重启后 VCam 虚拟麦克风端点(幽灵): " + $cntAfter)
} catch {
    Write-Warning ("重启音频服务失败: " + $_.Exception.Message)
    $failed++
}

Write-Output ("`n完成: 删除 USB 节点 " + $removed + " 个, 失败 " + $failed + " 个")
