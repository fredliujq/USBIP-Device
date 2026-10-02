# gen_projects.ps1 —— 批量生成 FilterGraph 全部 vcxproj（模板见 Docs\vcxproj.template）
$ErrorActionPreference = 'Stop'
$root      = 'D:\Project\QVDevice\FilterGraph'
$ffmpegInc = 'D:\Project\QVDevice\USBDeviceLib\third_party\ffmpeg\include'
$ffmpegLib = 'D:\Project\QVDevice\USBDeviceLib\third_party\ffmpeg\lib'
$usbLib    = 'D:\Project\QVDevice\USBDeviceLib\Build\bin\x64'
$template  = Get-Content (Join-Path $root 'Docs\vcxproj.template') -Raw -Encoding UTF8

$projects = @(
  @{ name='FgFramework';     type='DynamicLibrary'; dir="$root\Framework";                       target='fg';                out="$root\bin\";         srcs=@('FgPluginManager.cpp','FgRunning.cpp','FgMain.cpp'); includes="$root\SDK\Include"; defs='VCAM_FG_BUILD'; libs='';                                              libdirs='' },
  @{ name='VideoFileSource'; type='DynamicLibrary'; dir="$root\Filters\Sources\VideoFileSource"; target='fgfilter_vfile';    out="$root\bin\filters\"; srcs=@('VideoFileSource.cpp');                            includes="$root\SDK\Include;$ffmpegInc"; defs='';            libs='avformat.lib;avcodec.lib;avutil.lib;swscale.lib;swresample.lib'; libdirs=$ffmpegLib },
  @{ name='MjpegEncode';     type='DynamicLibrary'; dir="$root\Filters\Effects\MjpegEncode";     target='fgfilter_mjpegenc'; out="$root\bin\filters\"; srcs=@('MjpegEncode.cpp');                                includes="$root\SDK\Include;$ffmpegInc"; defs='';            libs='avcodec.lib;swscale.lib;avutil.lib';                            libdirs=$ffmpegLib },
  @{ name='UvcSink';         type='DynamicLibrary'; dir="$root\Filters\Renderers\UvcSink";       target='fgfilter_uvc';      out="$root\bin\filters\"; srcs=@('UvcSink.cpp');                                    includes="$root\SDK\Include;D:\Project\QVDevice\USBDeviceLib\SDK\Include"; defs=''; libs='camera-D.lib';                                          libdirs="$usbLib\Debug" },
  @{ name='UacSink';         type='DynamicLibrary'; dir="$root\Filters\Renderers\UacSink";       target='fgfilter_uac';      out="$root\bin\filters\"; srcs=@('UacSink.cpp');                                    includes="$root\SDK\Include;D:\Project\QVDevice\USBDeviceLib\SDK\Include"; defs=''; libs='audio-D.lib';                                          libdirs="$usbLib\Debug" },
  @{ name='TestHost';        type='Application';    dir="$root\Apps\TestHost";                   target='TestHost';          out="$root\bin\";         srcs=@('TestHost.cpp');                                   includes="$root\SDK\Include"; defs='';   libs='fg-D.lib';                                              libdirs="$root\bin" }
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