#Requires -Version 5.1
<#
.SYNOPSIS
    编译原生 NVENC 编码进程 nvenc_encoder.exe（可选组件）。
.DESCRIPTION
    产物放到 vendor\ffmpeg\，npm run build:engine 会把它一起带进安装包；
    引擎发现同目录的 nvenc_encoder.exe 就优先使用它（码率/几何热更新，
    不再为每次拥塞裁决重启 ffmpeg），失败会自动回退 ffmpeg。

    需要：一个 C++17 编译器。脚本按顺序找
      1. .tools\mingw64\bin\g++.exe（便携工具链，无需管理员）
      2. PATH 里的 g++ / cl（Visual Studio 开发者提示符）
    以及 NVENC 头文件 nvEncodeAPI.h：先找 .tools\nvenc\，再找 CMakeLists 里的
    CUDA/NVEnc SDK 路径，都没有时从 FFmpeg 的 nv-codec-headers 下载（可用 -Offline 禁止）。
.EXAMPLE
    .\scripts\build-native.ps1
.EXAMPLE
    .\scripts\build-native.ps1 -Offline -Compiler mingw
#>
[CmdletBinding()]
param(
    [ValidateSet('auto', 'mingw', 'msvc')]
    [string]$Compiler = 'auto',
    [switch]$Offline,
    [string]$OutFile = 'vendor\ffmpeg\nvenc_encoder.exe'
)

$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

function Step([string]$text) { Write-Host "`n==> $text" -ForegroundColor Cyan }
function Fail([string]$text) {
    Write-Host "`n[失败] $text" -ForegroundColor Red
    exit 1
}

$source = 'src\native\encoder\nvenc_encoder.cpp'
if (-not (Test-Path $source)) { Fail "找不到源码 $source" }

Step '定位 nvEncodeAPI.h'
$headerDir = $null
foreach ($candidate in @('.tools\nvenc', "$env:NVENC_INCLUDE_DIR")) {
    if ($candidate -and (Test-Path (Join-Path $candidate 'nvEncodeAPI.h'))) {
        $headerDir = (Resolve-Path $candidate).Path
        break
    }
}
if (-not $headerDir) {
    $sdkHints = @(
        'C:\Program Files\NVIDIA Corporation\NVEnc\include',
        'C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA'
    )
    foreach ($hint in $sdkHints) {
        if (Test-Path $hint) {
            $found = Get-ChildItem $hint -Recurse -Filter 'nvEncodeAPI.h' -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($found) { $headerDir = $found.DirectoryName; break }
        }
    }
}
if (-not $headerDir) {
    if ($Offline) { Fail '缺少 nvEncodeAPI.h，且指定了 -Offline。请把该头文件放到 .tools\nvenc\' }
    New-Item -ItemType Directory '.tools\nvenc' -Force | Out-Null
    $url = 'https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.1.14.0/include/ffnvcodec/nvEncodeAPI.h'
    Write-Host "下载 $url"
    try {
        Invoke-WebRequest $url -OutFile '.tools\nvenc\nvEncodeAPI.h' -TimeoutSec 120
    } catch {
        Fail "下载失败：$($_.Exception.Message)。可手动放置 nvEncodeAPI.h 到 .tools\nvenc\ 后重跑。"
    }
    $headerDir = (Resolve-Path '.tools\nvenc').Path
}
Write-Host "头文件：$headerDir"

Step '选择编译器'
$gpp = $null
if ($Compiler -ne 'msvc') {
    foreach ($candidate in @('.tools\mingw64\bin\g++.exe', 'g++.exe')) {
        if (Test-Path $candidate) { $gpp = (Resolve-Path $candidate).Path; break }
        $cmd = Get-Command $candidate -ErrorAction SilentlyContinue
        if ($cmd) { $gpp = $cmd.Source; break }
    }
}
$cl = Get-Command cl.exe -ErrorAction SilentlyContinue

if ($gpp -and $Compiler -ne 'msvc') {
    Write-Host "MinGW：$gpp"
    New-Item -ItemType Directory (Split-Path $OutFile -Parent) -Force | Out-Null
    & $gpp -O2 -std=c++17 -static -Wall -Wextra -Wno-unused-parameter `
        -I $headerDir $source -o $OutFile `
        -ld3d11 -ldxgi -ldxguid -luuid -lole32
    if ($LASTEXITCODE -ne 0) { Fail 'g++ 编译失败' }
} elseif ($cl -and $Compiler -ne 'mingw') {
    Write-Host "MSVC：$($cl.Source)"
    New-Item -ItemType Directory (Split-Path $OutFile -Parent) -Force | Out-Null
    & $cl /nologo /O2 /std:c++17 /EHsc /W3 "/I$headerDir" $source /Fe:$OutFile /link d3d11.lib dxgi.lib dxguid.lib ole32.lib
    if ($LASTEXITCODE -ne 0) { Fail 'cl 编译失败' }
} else {
    Fail @'
没有可用的 C++ 编译器。两种办法：
  1) 便携工具链（推荐，无需管理员）：
     https://github.com/brechtsanders/winlibs_mingw/releases
     下载 winlibs-x86_64-posix-seh-gcc-*-mingw-w64ucrt-*.7z，解压到 .tools\（得到 .tools\mingw64\bin\g++.exe）
  2) 安装 Visual Studio Build Tools（勾选“使用 C++ 的桌面开发”），
     在“x64 Native Tools Command Prompt for VS”里运行本脚本。
'@
}

Step '校验产物'
if (-not (Test-Path $OutFile)) { Fail "没有生成 $OutFile" }
$item = Get-Item $OutFile
Write-Host ''
Write-Host '编译完成：' -ForegroundColor Green
Write-Host ("  {0}  ({1:N0} KB, {2:yyyy-MM-dd HH:mm})" -f $item.FullName, ($item.Length / 1KB), $item.LastWriteTime)
Write-Host '  下一步：npm run build:engine（或直接 .\scripts\build-win.ps1 打包）'
