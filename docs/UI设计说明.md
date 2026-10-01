# QVDevice 添加 UAC（虚拟麦克风）UI 设计说明

> 范围：在现有“添加摄像头”流程上扩展，支持同时挂载 UVC（视频，CC10）与 UAC（音频，CC20）设备。
> 目标文件：`App/VNewCam/ui/AddCameraDialog.xaml` / `.xaml.cs`、`MainWindow.xaml` / `MainViewModel.cs`、`CameraManager.cpp`。

---

## 1. 整体思路

- 用户**只选一个视频文件**（沿用现有“浏览视频”按钮），不单独选音频文件。
- 程序探测文件：**有没有音轨**。
  - 无音轨（如彩条/纯视频）：只挂 UVC 摄像头，不挂麦克风。
  - 有音轨：出现 `是否添加声音` 勾选框；勾选后展开麦克风配置。
- 确定后，一条 `CamConfig` 同时描述视频流与（可选）音频流；`CameraManager::Attach` 据此决定是否额外挂载 CC20。

---

## 2. 添加对话框（AddCameraDialog）

### 2.1 卡片顺序（从上到下）

1. **基本信息卡**（现有）
   - 显示名称（TextBox）
   - 浏览视频文件（Button + 路径 TextBlock）
   - 选完文件后自动探测并填充下方视频配置（沿用现有 `OnBrowseVideo` 逻辑）

2. **视频配置卡**（现有，自动填充，只读/可选）
   - 分辨率、帧率、格式（由探测结果填写）

3. **麦克风卡片（AudioCard，按需出现）**
   - 默认整张隐藏（`Visibility=Collapsed`）。
   - 仅当所选文件**含音轨**时，整张卡显示，并出现 `是否添加声音` 勾选框。
   - 无音轨文件：整张卡不显示，不挂麦克风。

4. **保存路径 / 输出卡**（现有）

### 2.2 麦克风卡片 XAML 结构

```xml
<!-- 麦克风卡片：默认隐藏，选到“含音轨”文件才出现 -->
<Border x:Name="AudioCard" Background="White" CornerRadius="8" Padding="14" Margin="0,12,0,0"
        BorderBrush="{StaticResource BorderBrush}" BorderThickness="1" Visibility="Collapsed">
  <StackPanel>
    <!-- 仅当文件含音轨时可见（OnBrowseVideo 里置 Visible） -->
    <CheckBox x:Name="AudioEnableCheck" Content="是否添加声音（把文件音轨送虚拟麦克风）"
              Foreground="{StaticResource TextPrimary}" Visibility="Collapsed"
              Checked="OnAudioToggled" Unchecked="OnAudioToggled"/>
    <!-- 勾选后才展开：麦克风配置 -->
    <StackPanel x:Name="AudioConfigPanel" Visibility="Collapsed" Margin="0,8,0,0">
      <TextBlock Text="音源：与上方视频文件相同" Style="{StaticResource FieldLabel}"/>
      <Grid Margin="0,8,0,0">
        <Grid.ColumnDefinitions>
          <ColumnDefinition Width="*"/><ColumnDefinition Width="10"/><ColumnDefinition Width="*"/>
        </Grid.ColumnDefinitions>
        <StackPanel Grid.Column="0">
          <TextBlock Text="采样率" Style="{StaticResource FieldLabel}"/>
          <ComboBox x:Name="AudioRateBox" SelectedIndex="0">
            <ComboBoxItem Content="48000 Hz"/><ComboBoxItem Content="24000 Hz"/><ComboBoxItem Content="8000 Hz"/>
          </ComboBox>
        </StackPanel>
        <StackPanel Grid.Column="2">
          <TextBlock Text="声道" Style="{StaticResource FieldLabel}"/>
          <ComboBox x:Name="AudioChBox" SelectedIndex="0">
            <ComboBoxItem Content="单声道"/><ComboBoxItem Content="立体声"/>
          </ComboBox>
        </StackPanel>
      </Grid>
    </StackPanel>
  </StackPanel>
</Border>
```

### 2.3 后端行为（AddCameraDialog.xaml.cs）

**(a) `OnBrowseVideo`（现有 `:491`）**：探测后按 `HasAudio` 显隐

```csharp
AudioCard.Visibility = Visibility.Visible;            // 有音频能力才显示整张卡
AudioEnableCheck.Visibility = v.HasAudio ? Visibility.Visible : Visibility.Collapsed;
if (!v.HasAudio)
{
    AudioEnableCheck.IsChecked = false;
    AudioConfigPanel.Visibility = Visibility.Collapsed;
}
```

**(b) 新增 `OnAudioToggled`**

```csharp
private void OnAudioToggled(object sender, RoutedEventArgs e)
    => AudioConfigPanel.Visibility = AudioEnableCheck.IsChecked == true
        ? Visibility.Visible : Visibility.Collapsed;
```

**(c) 公开属性 + 编辑回填**

```csharp
public bool AudioEnabled =>
    AudioEnableCheck.Visibility == Visibility.Visible && AudioEnableCheck.IsChecked == true;
public int AudioRate   => AudioRateBox.SelectedIndex switch { 1 => 24000, 2 => 8000, _ => 48000 };
public int AudioChannels => AudioChBox.SelectedIndex == 1 ? 2 : 1;
```

编辑模式构造函数（现有 `:174` 那段）回填：

```csharp
if (cam.AudioEnabled)
{
    AudioCard.Visibility = Visibility.Visible;
    AudioEnableCheck.Visibility = Visibility.Visible;
    AudioEnableCheck.IsChecked = true;
    AudioConfigPanel.Visibility = Visibility.Visible;
    AudioRateBox.SelectedIndex   = cam.AudioRate == 24000 ? 1 : (cam.AudioRate == 8000 ? 2 : 0);
    AudioChBox.SelectedIndex     = cam.AudioChannels == 2 ? 1 : 0;
}
```

回填需包在现有 `_loading` 守卫里，避免触发误降级。

---

## 3. 主列表显示（MainWindow）

- 每个摄像头配置 = **一行**，使用错位（staggered）两子行表示内部两个流：

```
● 我的摄像头             [UVC] 已挂载  1920x1080 30fps
   ↳ 麦克风              [UAC] 已挂载  48000Hz 单声道
```

- 仅在 `AudioEnabled` 为真时显示“麦克风”子行；无音频的摄像头只显示 UVC 一行。
- 子行左侧用缩进/连接符区分，状态徽标分别标注 `[UVC]` / `[UAC]`。

---

## 4. 数据模型与后端接线

- `CamConfig` 新增字段：`AudioEnabled`、`AudioRate`、`AudioChannels`，以及设备 GUID：`VideoGuid`（CC10）、`AudioGuid`（CC20，未启用音频时为空）。
- `MainViewModel.ProbeVideoAsync` 返回 `HasAudio`（沿用现有 `probeVideo` 探测，补一个“有没有音频流”）。这是“选文件后才弹勾选框”的数据来源。
- 添加配置（对话框）时生成设备 GUID 并随 `addCamera` 一起下发，后端持久化；编辑时原样回传、不变（见第 5 节）。
- `CameraManager::Attach`：若 `AudioEnabled` 为真，在挂 CC10 后额外挂 CC20，并绑定音频流（采样率/声道）；每台设备 ATTACH 时带上它自己的 GUID（见第 5 节）。
- 卸载/停止时一并移除 CC20。

---

## 5. 设备 GUID 设计

- **GUID 与设备关联，不与配置关联**：每个实际挂载的设备实例（CC10 视频、CC20 音频）各自拥有独立 `GUID`，**一个设备一个 GUID**。GUID 标识的是“设备”，不是“配置条目”。
- **创建即生成（在“添加对话框”里，不留到以后）**：添加一个摄像头配置时，按实际要挂载的设备数量分别生成 GUID——CC10 一个；若启用音频，CC20 再单独一个。**CC10 与 CC20 不复用同一 GUID**。生成后随 `addCamera` 的 `videoGuid` / `audioGuid` 下发，后端持久化。
- **修改保持不变**：编辑/保存已有配置时，对应设备已有的 GUID **原样回传、不重新生成**；只有“新增设备”（如原本无音频、后来勾选启用音频新增了 CC20）才为新设备生成新 GUID。这样驱动侧把同一 GUID 认作同一个设备实例。
- **ATTACH 时传给驱动**：`CameraManager::Attach` 在创建每个设备（CC10 / CC20）时，把**该设备自己的 GUID** 传给 `DeviceBus::CreateDevice`（作为设备实例的属性/上下文传入内核驱动），驱动据此：
  - 绑定固定设备实例，避免每次 ATTACH 都生成新的孤儿实例（也利于前面 `clean_ghosts.ps1` 按 `USB\VID_BB10*` 精确清理）。
  - 在“设备管理器/录音设备”中稳定呈现，不随重启/重挂而变名。
- **InstanceId 建议派生自各自 GUID**（可选）：`USB\VID_BB10&PID_CC10\` + CC10 的 GUID 后缀、`USB\VID_BB10&PID_CC20\` + CC20 的 GUID 后缀，使得 `pnputil` 清理与调试时可直接按 GUID 定位到具体某个设备（视频或音频，互不影响）。

## 6. 关键约束（重申）

- Windows 下 USB 音频**已支持双通道（立体声）**，下拉提供单声道 / 立体声可选。
- 采样率优先 48000Hz；下拉提供 24000 / 8000 备选。
- 选文件无音轨 → 不显示任何音频 UI，行为与现有纯视频一致，零回归。

---

## 6. 行为流程图

```
添加设备（新增）
   └─ 生成 GUID（仅新增时；编辑复用原 GUID）写入 CamConfig.Guid
选视频文件
   └─ OnBrowseVideo 探测
        ├─ 有音轨 ──> AudioCard 显示 + "是否添加声音" 勾选框出现
        │               └─ 勾选 ──> AudioConfigPanel 展开（采样率/声道）
        │               └─ 不勾选 ─> 不挂麦克风，仅 UVC
        └─ 无音轨 ──> AudioCard 整个隐藏，仅 UVC
确定
   └─ CamConfig{ AudioEnabled, AudioRate, AudioChannels, Devices[Guid...] }
        └─ CameraManager::Attach（每个设备传各自 Guid）
             ├─ 挂 CC10 (UVC)，自带 Guid
             └─ AudioEnabled ? 挂 CC20 (UAC，独立 Guid) : 不挂
```
