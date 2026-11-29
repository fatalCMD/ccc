<#
.SYNOPSIS
Build, test and package the localization patch: the localized DLL plus the
dictionaries, nothing else.

.DESCRIPTION
The patch installs on top of an existing Cinematic Conversation Camera
install (the base mod already ships SD.ini, the docs and the licenses).
Output: one zip - SceneDirector.dll, the Languages folder (en template,
zh, the translator guide) and a short install note - plus a SHA256 sidecar.

.PARAMETER SkipBuild
Reuse the existing Release build; tests still run.

.PARAMETER CMake
Path to cmake.exe when it is not on PATH.

.PARAMETER VcpkgRoot
Location of the vcpkg checkout (defaults to VCPKG_ROOT).
#>
[CmdletBinding()]
param([switch]$SkipBuild, [string]$CMake = 'cmake', [string]$VcpkgRoot = $env:VCPKG_ROOT)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $VcpkgRoot) { throw 'Set VCPKG_ROOT or pass -VcpkgRoot.' }
$env:VCPKG_ROOT = $VcpkgRoot
$versionMatch = Select-String -LiteralPath "$root/CMakeLists.txt" -Pattern 'VERSION\s+(\d+\.\d+\.\d+)' | Select-Object -First 1
if (-not $versionMatch) { throw 'No project version found.' }
$version = $versionMatch.Matches[0].Groups[1].Value
$cmakeExe = (Get-Command $CMake -ErrorAction Stop).Source
$ctest = Join-Path (Split-Path $cmakeExe) 'ctest.exe'
if (-not $SkipBuild) {
    & $cmakeExe --build "$root/build/skyrim" --config Release --parallel 8
    if ($LASTEXITCODE) { throw 'Release build failed.' }
}
& $ctest --test-dir "$root/build/skyrim" -C Release --output-on-failure --no-tests=error
if ($LASTEXITCODE) { throw 'Release tests failed.' }
$dll = Get-Item -LiteralPath "$root/build/skyrim/Release/SceneDirector.dll"
if ($dll.VersionInfo.FileVersion -ne "$version.0") { throw 'DLL/project version mismatch.' }
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$stage = Join-Path $root "build/patch-$version-$stamp"
$binary = Join-Path $stage 'SKSE/Plugins'
New-Item -ItemType Directory -Force -Path "$binary/SceneDirector/Languages" | Out-Null
Copy-Item -LiteralPath $dll.FullName -Destination $binary
Copy-Item -Path "$root/config/Languages/*" -Destination "$binary/SceneDirector/Languages"

$readme = @"
Cinematic Conversation Camera $version 汉化补丁
================================================

安装(覆盖到游戏 Data 目录,或作为 MO2 模组安装):
  SKSE/Plugins/SceneDirector.dll        汉化版主程序
  SKSE/Plugins/SceneDirector/Languages/ 界面词典(简体中文 + 英文模板)

需要已安装原版 Cinematic Conversation Camera(本补丁只覆盖其 DLL 并新增
词典文件,不包含 SD.ini 与文档)。进游戏后在 SKSE Menu Framework 的
Cinematic Conversation Camera > About > Language 里选择"简体中文"。

中文显示需要 SKSE Menu Framework 的 CJK 字体:
  SKSEMenuFramework.ini 中 [Fonts] EnableChinese=true,
  并在 Data/SKSE/Plugins/Fonts/ 放置覆盖中文的字体(默认 CN.ttf)。

词典即数据:改进翻译只需编辑 Languages 里的 JSON 文件,无需重新编译;
新增语言按 How To Translate 说明复制 English.json 填写即可。
本补丁基于 GPL-3.0 授权的源码构建,完整源码见项目仓库与本补丁对应的
git 提交。
"@
$readmePath = Join-Path $stage '汉化说明.txt'
Set-Content -LiteralPath $readmePath -Value $readme -Encoding UTF8

$out = Join-Path $root 'package'
New-Item -ItemType Directory -Force -Path $out | Out-Null
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$name = "Cinematic Conversation Camera $version 汉化补丁"
$zip = Join-Path $out "$name.zip"
foreach ($existing in @($zip, "$zip.sha256")) {
    if (Test-Path -LiteralPath $existing) {
        $backup = Join-Path $out "backups/$stamp"
        New-Item -ItemType Directory -Force -Path $backup | Out-Null
        Copy-Item -LiteralPath $existing -Destination $backup
        Remove-Item -LiteralPath $existing
    }
}
$prefix = [IO.Path]::GetFullPath($stage).TrimEnd('\') + '\'
$archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($file in Get-ChildItem -LiteralPath $stage -File -Recurse | Sort-Object FullName) {
        $entryName = $file.FullName.Substring($prefix.Length).Replace('\', '/')
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $entryName,
            [IO.Compression.CompressionLevel]::Optimal)
    }
} finally {
    $archive.Dispose()
}
$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
"$hash  $([IO.Path]::GetFileName($zip))" | Set-Content -LiteralPath "$zip.sha256" -Encoding ascii
Write-Output "Prepared: $zip"
Write-Output "Staging: $stage"
