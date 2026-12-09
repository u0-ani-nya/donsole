# build.ps1 —— 在 Windows 上构建 donsole-t（Qt6 终端窗口）
#
# 用法:
#   powershell -ExecutionPolicy Bypass -File .\build.ps1
#   .\build.ps1 -QtDir C:\Qt\6.9.3\msvc2022_64     # 手动指定 Qt
#   .\build.ps1 -Dist                              # 顺手用 windeployqt 打包到 dist\
#
# 需要: MSVC 2022「使用 C++ 的桌面开发」+ Windows SDK 10 (1809+),
#       CMake >= 3.16, Qt6 Widgets/Network (MSVC 2022 x64 版)
#
# 注: 所有外部命令都通过 cmd + 文件重定向执行。受限环境（沙箱）里
#     PowerShell/CMake 用管道捕获子进程输出会被拒绝，重定向到文件最稳。

[CmdletBinding()]
param(
    [string]$QtDir = '',
    [string]$BuildDir = 'build',
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo')][string]$Config = 'Release',
    [switch]$Dist,
    [string]$CMake = '',
    [string]$Generator = ''      # 默认用 "Visual Studio 17 2022"；需要时传 "Ninja"
)

$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

function Find-Exe([string]$name, [string[]]$extra) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($p in $extra) { if ($p -and (Test-Path $p)) { return $p } }
    return ''
}

# 跑一条 cmd 命令行，输出写进日志文件；返回退出码
function Invoke-Logged([string]$cmdline, [string]$logName, [string]$vcvars = '') {
    $log = Join-Path $root "$BuildDir\logs\$logName"
    New-Item -ItemType Directory -Force -Path (Split-Path $log) | Out-Null
    $prefix = if ($vcvars) { "call `"$vcvars`" >nul 2>&1 && " } else { '' }
    cmd.exe /c "$prefix$cmdline > `"$log`" 2>&1"
    return $LASTEXITCODE
}

# ---- Qt ----
if (-not $QtDir) {
    if ($env:QTDIR) { $QtDir = $env:QTDIR }
}
if (-not $QtDir) {
    $found = Get-ChildItem -Path 'C:\Qt', "$env:USERPROFILE\Qt", "$root\..\.tool\Qt" -Directory -ErrorAction SilentlyContinue |
        ForEach-Object { Get-ChildItem $_.FullName -Directory -ErrorAction SilentlyContinue } |
        Where-Object { $_.Name -in @('msvc2022_64', 'msvc2019_64', 'msvc2022_arm64') } |
        Sort-Object FullName -Descending |
        Where-Object { Test-Path (Join-Path $_.FullName 'lib\cmake\Qt6\Qt6Config.cmake') } |
        Select-Object -First 1
    if ($found) { $QtDir = $found.FullName }
}
if (-not $QtDir -or -not (Test-Path (Join-Path $QtDir 'lib\cmake\Qt6\Qt6Config.cmake'))) {
    throw "找不到 Qt6（需要 lib\cmake\Qt6\Qt6Config.cmake）。用 -QtDir 指定，例如 -QtDir C:\Qt\6.9.3\msvc2022_64"
}
Write-Host "Qt:    $QtDir" -ForegroundColor DarkGray

# ---- CMake ----
if (-not $CMake) { $CMake = Find-Exe 'cmake' @("$root\..\.tool\py\cmake\data\bin\cmake.exe", "$root\.tool\py\cmake\data\bin\cmake.exe") }
if (-not $CMake) { throw "找不到 cmake（pip install cmake，或安装 CMake 并加入 PATH）" }

# ---- MSVC 环境（cl.exe 不在默认 PATH 里，需要 vcvars64）----
$vcvars = ''
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { throw "找不到 vswhere.exe；请安装 Visual Studio 2022 的「使用 C++ 的桌面开发」" }
    $vsPath = & $vswhere -products * -latest -property installationPath
    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { throw "缺少 vcvars64.bat：请安装「使用 C++ 的桌面开发」工作负载" }
    Write-Host "MSVC:  $vsPath" -ForegroundColor DarkGray
}
if (-not (Test-Path $BuildDir)) { New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null }

# ---- 1) 预生成 main.moc（跳过 AUTOMOC，避开受限环境的子进程限制）----
$genDir = Join-Path $root "$BuildDir\generated"
New-Item -ItemType Directory -Force -Path $genDir | Out-Null
$moc = Join-Path $QtDir 'bin\moc.exe'
if (-not (Test-Path $moc)) { throw "找不到 moc.exe: $moc" }
$mocInc = @(
    "-I$QtDir\include", "-I$QtDir\include\QtCore", "-I$QtDir\include\QtGui",
    "-I$QtDir\include\QtWidgets", "-I$QtDir\include\QtNetwork", "-I$QtDir\mkspecs\win32-msvc",
    "-I$root\src", "-I$root\third_party\libvterm\include"
) -join ' '
$mocCmd = "`"$moc`" -DUNICODE -D_UNICODE -DQT_CORE_LIB -DQT_GUI_LIB -DQT_WIDGETS_LIB -DQT_NETWORK_LIB " +
          "-DWIN32 -DWIN64 -D_WIN32_WINNT=0x0A00 $mocInc " +
          "-o `"$genDir\main.moc`" `"$root\src\main.cpp`""
$rc = Invoke-Logged $mocCmd 'moc.log' $vcvars
if ($rc -ne 0 -or -not (Test-Path "$genDir\main.moc")) {
    Get-Content (Join-Path $root "$BuildDir\logs\moc.log") -ErrorAction SilentlyContinue | Select-Object -Last 20
    throw "moc 生成 main.moc 失败"
}

# ---- 2) 配置 ----
$genArgs = "-S `"$root\src`" -B `"$root\$BuildDir`" -DDONSOLE_MANUAL_MOC=ON -DCMAKE_PREFIX_PATH=`"$QtDir`""
if ($Generator) { $genArgs += " -G `"$Generator`"" } else { $genArgs += " -G `"Visual Studio 17 2022`" -A x64" }
$rc = Invoke-Logged "`"$CMake`" $genArgs" 'configure.log' $vcvars
Get-Content (Join-Path $root "$BuildDir\logs\configure.log") -ErrorAction SilentlyContinue | Select-Object -Last 6 | ForEach-Object { Write-Host "  $_" -ForegroundColor DarkGray }
if ($rc -ne 0) { throw "cmake 配置失败（见 configure.log）" }

# ---- 3) 编译 ----
$rc = Invoke-Logged "`"$CMake`" --build `"$root\$BuildDir`" --config $Config" 'compile.log' $vcvars
if ($rc -ne 0) {
    Get-Content (Join-Path $root "$BuildDir\logs\compile.log") -ErrorAction SilentlyContinue | Select-Object -Last 40
    throw "编译失败（见 compile.log）"
}

$candidates = @("$root\$BuildDir\$Config\donsole-t.exe", "$root\$BuildDir\donsole-t.exe")
$exe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $exe) { throw "没有生成 donsole-t.exe" }
Write-Host "构建完成: $exe" -ForegroundColor Green

# ---- 4) 可选：打包 Qt 运行库 ----
if ($Dist) {
    $distDir = Join-Path $root 'dist'
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null
    Copy-Item $exe (Join-Path $distDir 'donsole-t.exe') -Force

    Write-Host "复制 Qt 运行库..." -ForegroundColor DarkGray
    Get-ChildItem (Join-Path $QtDir 'bin') -Filter 'Qt6*.dll' |
        Where-Object { $_.Name -notmatch 'd\.dll$' } |
        ForEach-Object { Copy-Item $_.FullName $distDir -Force }
    # WebEngine 的 GPU/软件渲染依赖（windeployqt 会做，我们手工补）
    foreach ($extra in 'd3dcompiler_47.dll', 'opengl32sw.dll') {
        foreach ($dir in @($QtDir, (Join-Path $QtDir 'bin'))) {
            $src = Join-Path $dir $extra
            if (Test-Path $src) { Copy-Item $src $distDir -Force; break }
        }
    }
    foreach ($exeName in 'QtWebEngineProcess.exe', 'qt.conf') {
        $src = Join-Path $QtDir "bin\$exeName"
        if (Test-Path $src) { Copy-Item $src $distDir -Force }
    }

    $plugins = @{
        'platforms'          = @('qwindows.dll')
        'styles'             = @('qmodernwindowsstyle.dll', 'qwindowsvistastyle.dll')
        'tls'                = @('qschannelbackend.dll', 'qopensslbackend.dll', 'qcertonlybackend.dll')
        'imageformats'       = @('qjpeg.dll', 'qico.dll', 'qgif.dll', 'qwebp.dll', 'qsvg.dll')
        'networkinformation' = @('qnetworklistmanager.dll')
    }
    foreach ($sub in $plugins.Keys) {
        $src = Join-Path $QtDir "plugins\$sub"
        if (-not (Test-Path $src)) { continue }
        $dst = Join-Path $distDir $sub
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        foreach ($f in $plugins[$sub]) {
            if (Test-Path (Join-Path $src $f)) { Copy-Item (Join-Path $src $f) $dst -Force }
        }
    }

    # 默认不发 WT 的 OpenConsole 后端（OpenConsole 会把子进程拉到 Low 完整性，见问题记录）。
    # 需要时设置环境变量 DONSOLE_WT_CONPTY=1 再打包。
    if ($env:DONSOLE_WT_CONPTY -eq '1') {
        $conptyDir = Join-Path $root 'third_party\conpty'
        foreach ($f in 'conpty.dll', 'OpenConsole.exe') {
            $src = Join-Path $conptyDir $f
            if (Test-Path $src) { Copy-Item $src $distDir -Force }
        }
    }

    Write-Host "复制 Qt WebEngine 资源（L2D 用）..." -ForegroundColor DarkGray
    $res = Join-Path $QtDir 'resources'
    if (Test-Path $res) {
        Copy-Item $res (Join-Path $distDir 'resources') -Recurse -Force
    }
    $loc = Join-Path $QtDir 'translations\qtwebengine_locales'
    if (Test-Path $loc) {
        Copy-Item $loc (Join-Path $distDir 'translations\qtwebengine_locales') -Recurse -Force
    }

    Write-Host "复制 assets（背景 / Live2D 模型）..." -ForegroundColor DarkGray
    $assets = Join-Path $root 'assets'
    if (Test-Path $assets) {
        Remove-Item (Join-Path $distDir 'assets') -Recurse -Force -ErrorAction SilentlyContinue
        Copy-Item $assets (Join-Path $distDir 'assets') -Recurse -Force
    }
    Write-Host "已打包到: $distDir" -ForegroundColor Green
}
