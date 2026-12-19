# SPDX-License-Identifier: AGPL-3.0-or-later
# Shadow Launcher single-exe installer builder (Inno Setup 6).
#
# 用法（一般由 tools/pack-release.ps1 在打完 zip 后自动调用）：
#   pwsh -File tools/build-installer.ps1
#   pwsh -File tools/build-installer.ps1 -Stage D:\latest-code\shadow-v2\dist\ShadowLauncher
#
# 产物：dist\ShadowLauncher-Setup-<版本>-win64.exe（单文件、按当前用户安装、无 UAC）
#
# 依赖：Inno Setup 6（winget install JRSoftware.InnoSetup）。装好一次就够。
# 前置：Stage 必须是 tools/pack-release.ps1 产出的干净目录；脚本会挡住
#       带有本机运行残留（.minecraft / _update / logs / 协议标记）的 staging。
param(
    [string]$ProjectRoot = "D:\latest-code\shadow-v2",
    [string]$Stage       = "",
    [string]$OutDir      = "",
    [string]$Iscc        = "",
    [switch]$AllowDirty
)
$ErrorActionPreference = "Stop"

# ---- 1. 版本号：唯一源 src/version.h ----
$verFile = Join-Path $ProjectRoot "src\version.h"
if (-not (Test-Path $verFile)) { throw "not found: $verFile" }
$m = Select-String -Path $verFile -Pattern 'SHADOW_DISPLAY_VERSION\s+"([^"]+)"' | Select-Object -First 1
if (-not $m) { throw "SHADOW_DISPLAY_VERSION not found in $verFile" }
$display = $m.Matches.Groups[1].Value          # v2.0.0
$appVer  = $display.TrimStart("v", "V")        # 2.0.0
$fileVer = if ($appVer -match '^\d+\.\d+\.\d+$') { "$appVer.0" } else { "0.0.0.0" }

if (-not $Stage)  { $Stage  = Join-Path $ProjectRoot "dist\ShadowLauncher" }
if (-not $OutDir) { $OutDir = Join-Path $ProjectRoot "dist" }

# ---- 2. 找 ISCC ----
if (-not $Iscc) {
    $cands = @(
        (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe"),
        (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"),
        (Join-Path $env:ProgramFiles "Inno Setup 6\ISCC.exe")
    ) | Where-Object { $_ -and (Test-Path $_) }
    $Iscc = $cands | Select-Object -First 1
}
if (-not $Iscc) {
    throw "ISCC.exe not found. Install Inno Setup 6 first:  winget install JRSoftware.InnoSetup"
}
Write-Host "Shadow Launcher installer builder"
Write-Host "  version : $display ($appVer / $fileVer)"
Write-Host "  stage   : $Stage"
Write-Host "  iscc    : $Iscc"

# ---- 3. staging 体检 ----
if (-not (Test-Path $Stage)) { throw "staging dir not found: $Stage - run tools/pack-release.ps1 first" }
$exe = Join-Path $Stage "ShadowLauncher.exe"
if (-not (Test-Path $exe)) { throw "staging has no ShadowLauncher.exe: $Stage" }

# 这些是「开发机跑过一次启动器」的残留，装进安装包会改变新用户首启行为。
$junk = @(".minecraft", "_update", "logs", "agreement_consent.txt", "versions.json") |
    Where-Object { Test-Path (Join-Path $Stage $_) }
if ($junk) {
    $msg = "staging 里有本机运行残留（会被 .iss 的 Excludes 排除，但最好重打）： " + ($junk -join ", ")
    if ($AllowDirty) { Write-Host "  ! $msg" -ForegroundColor Yellow }
    else { throw $msg + "`n  先跑 tools/pack-release.ps1 生成干净 staging，或加 -AllowDirty 强制继续。" }
}

$files = (Get-ChildItem $Stage -Recurse -File).Count
$rawMB = [math]::Round(((Get-ChildItem $Stage -Recurse -File | Measure-Object Length -Sum).Sum) / 1MB, 1)
Write-Host "  payload : $files files, $rawMB MB"

# ---- 4. 编译 ----
$iss = Join-Path $ProjectRoot "installer\ShadowLauncher.iss"
if (-not (Test-Path $iss)) { throw "not found: $iss" }
$icon = Join-Path $ProjectRoot "resources\app.ico"

$args = @(
    "/Qp",                                  # 进度 + 错误才输出
    "/DAppVersion=$appVer",
    "/DDisplayVersion=$display",
    "/DFileVersion=$fileVer",
    "/DSrcDir=$Stage",
    "/DOutputDir=$OutDir",
    "/DSetupIcon=$icon",
    $iss
)
& $Iscc @args
if ($LASTEXITCODE -ne 0) { throw "ISCC failed with exit code $LASTEXITCODE" }

$out = Join-Path $OutDir ("ShadowLauncher-Setup-" + $display + "-win64.exe")
if (-not (Test-Path $out)) { throw "expected output missing: $out" }
$setupMB = [math]::Round((Get-Item $out).Length / 1MB, 1)
$sha = (Get-FileHash $out -Algorithm SHA256).Hash.ToLower()
Write-Host ""
Write-Host ("DONE  " + $out)
Write-Host ("      " + $setupMB + " MB   SHA256 " + $sha)
