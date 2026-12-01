# install.ps1 —— 把已经构建好的 donsole-t 装到用户目录
#
# 用法:
#   powershell -ExecutionPolicy Bypass -File .\install.ps1            # 装到 %LOCALAPPDATA%\Programs\donsole
#   .\install.ps1 -NoPath                                            # 不改 PATH
#   .\install.ps1 -Target 'D:\Apps\donsole'
#
# 前置：先跑 build.ps1 -Dist，保证 dist\ 里有 donsole-t.exe 和 Qt 运行库。

[CmdletBinding()]
param(
    [string]$Target = (Join-Path $env:LOCALAPPDATA 'Programs\donsole'),
    [switch]$NoPath
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$dist = Join-Path $root 'dist'

if (-not (Test-Path (Join-Path $dist 'donsole-t.exe'))) {
    throw "没有 $dist\donsole-t.exe。先运行: .\build.ps1 -QtDir <Qt> -Dist"
}

New-Item -ItemType Directory -Force -Path $Target | Out-Null
Copy-Item (Join-Path $dist '*') $Target -Recurse -Force
Write-Host "已安装到: $Target" -ForegroundColor Green

if (-not $NoPath) {
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    $parts = @($userPath -split ';' | Where-Object { $_ })
    if ($parts -notcontains $Target) {
        $newPath = (@($parts) + $Target) -join ';'
        [Environment]::SetEnvironmentVariable('Path', $newPath, 'User')
        Write-Host "已把 $Target 加入用户 PATH（新开的终端生效）" -ForegroundColor Green
    } else {
        Write-Host "PATH 里已有 $Target"
    }
}

Write-Host ""
Write-Host "运行方式:" -ForegroundColor Cyan
Write-Host "  donsole-t.exe              # 开窗口（bash 优先，其次 powershell）"
Write-Host "  donsole-t.exe --shell cmd.exe"
Write-Host "  donsole-t.exe --dir <项目目录>"
