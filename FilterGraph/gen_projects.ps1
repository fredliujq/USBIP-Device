# gen_projects.ps1 —— 批量生成 FilterGraph 全部 vcxproj（模板见 Docs\vcxproj.template）
$ErrorActionPreference = 'Stop'
$root      = 'D:\Project\QVDevice\FilterGraph'
$ffmpegInc = 'D:\Project\QVDevice\USBDeviceLib\third_party\ffmpeg\include'
$ffmpegLib = 'D:\Project\QVDevice\USBDeviceLib\third_party\ffmpeg\lib'
$usbLib    = 'D:\Project\QVDevice\USBDeviceLib\Build\bin\x64'
$template  = Get-Content (Join-Path $root 'Docs\vcxproj.template') -Raw -Encoding UTF8

# ---- 输出目录：按配置分开（与老程序 RunFiles\$(Configuration) 同一套约定）----
#   Debug 与 Release 的插件用的是同一个插件 GUID，若两者都输出到同一个 filters
#   目录，插件管理器按目录枚举并取第一个 GUID 匹配者 —— Release 程序会加载到
#   Debug 插件（旧代码），改了代码却测不到，非常隐蔽。
#   程序启动时的插件目录 = ExeDir()\filters，随配置自动对上，无需改代码。
# 【注意】'\$(Configuration)' 必须用单引号拼接：双引号里 PowerShell 会把它当作
#   子表达式展开成空串，导致又退回不区分配置的目录。
$outBin     = $root + '\bin\$(Configuration)\'
$outFilters = $root + '\bin\$(Configuration)\filters\'
$usbLibCfg  = $usbLib + '\$(Configuration)'

# 【注意】依赖库名也随配置不同（camera-D / camera-R、audio-D / audio-R、fg-D / fg-R），
#   模板里的 {{LIBS}} 是单值的，因此这些工程的 AdditionalDependencies 在已提交的
#   vcxproj 中是按 Configuration 条件分别写的；重新生成时需同步维护该条件。
$projects = @(
  @{ name='FgFramework';     type='DynamicLibrary'; dir="$root\Framework";                       target='fg';                out=$outBin;     srcs=@('FgPluginManager.cpp','FgRunning.cpp','FgMain.cpp'); includes="$root\SDK\Include"; defs='VCAM_FG_BUILD'; libs='';                                              libdirs='' },
  @{ name='VideoFileSource'; type='DynamicLibrary'; dir="$root\Filters\Sources\VideoFileSource"; target='fgfilter_vfile';    out=$outFilters; srcs=@('VideoFileSource.cpp');                            includes="$root\SDK\Include;$ffmpegInc"; defs='';            libs='avformat.lib;avcodec.lib;avutil.lib;swscale.lib;swresample.lib'; libdirs=$ffmpegLib },
  @{ name='MjpegEncode';     type='DynamicLibrary'; dir="$root\Filters\Effects\MjpegEncode";     target='fgfilter_mjpegenc'; out=$outFilters; srcs=@('MjpegEncode.cpp');                                includes="$root\SDK\Include;$ffmpegInc"; defs='';            libs='avcodec.lib;swscale.lib;avutil.lib';                            libdirs=$ffmpegLib },
  @{ name='UvcSink';         type='DynamicLibrary'; dir="$root\Filters\Renderers\UvcSink";       target='fgfilter_uvc';      out=$outFilters; srcs=@('UvcSink.cpp');                                    includes="$root\SDK\Include;D:\Project\QVDevice\USBDeviceLib\SDK\Include"; defs=''; libs='camera-D.lib;camera-R.lib';                       libdirs=$usbLibCfg },
  @{ name='UacSink';         type='DynamicLibrary'; dir="$root\Filters\Renderers\UacSink";       target='fgfilter_uac';      out=$outFilters; srcs=@('UacSink.cpp');                                    includes="$root\SDK\Include;D:\Project\QVDevice\USBDeviceLib\SDK\Include"; defs=''; libs='audio-D.lib;audio-R.lib';                          libdirs=$usbLibCfg },
  @{ name='TestHost';        type='Application';    dir="$root\Apps\TestHost";                   target='TestHost';          out=$outBin;     srcs=@('TestHost.cpp');                                   includes="$root\SDK\Include"; defs='';   libs='fg-D.lib;fg-R.lib';                                      libdirs=$outBin }
)

foreach ($p in $projects) {
  $guid = [guid]::NewGuid().ToString().ToUpper()
  $srcsXml = ($p.srcs | ForEach-Object { '    <ClCompile Include="' + $_ + '" />' }) -join "`r`n"
  $xml = $template
  $xml = $xml.Replace('{{GUID}}', $guid).Replace('{{NAME}}', $p.name).Replace('{{TYPE}}', $p.type)
  $xml = $xml.Replace('{{TARGET}}', $p.target).Replace('{{OUTDIR}}', $p.out)
  $xml = $xml.Replace('{{INCLUDES}}', $p.includes).Replace('{{DEFS}}', $p.defs)
  $xml = $xml.Replace('{{LIBS}}', $p.libs).Replace('{{LIBDIRS}}', $p.libdirs)
  $xml = $xml.Replace('{{SUBSYS}}', $(if ($p.type -eq 'Application') { 'Console' } else { 'Windows' }))
  $xml = $xml.Replace('{{SOURCES}}', $srcsXml)
  $path = Join-Path $p.dir ($p.name + '.vcxproj')
  [IO.File]::WriteAllText($path, $xml)
  Write-Output "WROTE $path"
}

Remove-Item "$root\bin\filters\fgfilter_file-*","$root\bin\filters\fgfilter_decode-*","$root\bin\filters\fgfilter_resample-*","$root\bin\filters\fgfilter_scale-*","$root\bin\filters\fgfilter_encode-*" -Force -ErrorAction SilentlyContinue
"DONE"