#!/usr/bin/env bash
# 构建 donsole 的 .deb（amd64）
#   ./packaging/deb/build.sh [版本号]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
VER="${1:-$(sed -n 's/^VERSION="\(.*\)"/\1/p' "$ROOT/bin/donsole" | head -1)}"
STAGE="/tmp/donsole-deb-$$"
PKG="$STAGE/donsole_${VER}_amd64"

command -v dpkg-deb >/dev/null || { echo "需要 dpkg-deb"; exit 1; }
[ -x "$ROOT/build/donsole-t" ] || { echo "先 ./build.sh 生成 build/donsole-t"; exit 1; }

mkdir -p "$PKG"/{DEBIAN,usr/bin,usr/share/applications,usr/share/doc/donsole}
mkdir -p "$PKG/usr/share/icons/hicolor/256x256/apps"
mkdir -p "$PKG/usr/lib/donsole"/{bin,build,assets,docs,tools}

cp "$ROOT/bin/donsole" "$ROOT/bin/donsole-d.py" "$PKG/usr/lib/donsole/bin/"
cp "$ROOT/build/donsole-t" "$PKG/usr/lib/donsole/build/"
cp "$ROOT/README.md" "$ROOT/SKILL.md" "$ROOT/build.sh" "$PKG/usr/lib/donsole/"
cp "$ROOT/docs/"*.md "$PKG/usr/lib/donsole/docs/" 2>/dev/null || true
cp -r "$ROOT/assets/backgrounds" "$ROOT/assets/web" "$PKG/usr/lib/donsole/assets/"
cp "$ROOT/assets/mosaic.rgb" "$ROOT/assets/wallpaper-2560x1600.jpg" \
   "$ROOT/assets/icon-donsole.png" "$PKG/usr/lib/donsole/assets/" 2>/dev/null || true

chmod +x "$PKG/usr/lib/donsole/bin/donsole" "$PKG/usr/lib/donsole/bin/donsole-d.py" "$PKG/usr/lib/donsole/build/donsole-t"
ln -sf ../lib/donsole/bin/donsole "$PKG/usr/bin/donsole"
cp "$ROOT/assets/icon-donsole.png" "$PKG/usr/share/icons/hicolor/256x256/apps/donsole.png"
cp "$ROOT/README.md" "$PKG/usr/share/doc/donsole/README.md"

cat > "$PKG/usr/share/applications/donsole.desktop" <<'DESK'
[Desktop Entry]
Type=Application
Name=donsole
Comment=Shared terminal for you and the agent (Live2D companion included)
Exec=donsole
Icon=donsole
Terminal=false
Categories=System;TerminalEmulator;
DESK

SIZE=$(du -sk "$PKG/usr" | cut -f1)
cat > "$PKG/DEBIAN/control" <<CTRL
Package: donsole
Version: $VER
Section: utils
Priority: optional
Architecture: amd64
Maintainer: u0-ani-nya <pzy2002@aliyun.com>
Installed-Size: $SIZE
Depends: python3 (>= 3.8), bash (>= 4.4), jq, libc6 (>= 2.34), libstdc++6, libqt6core6t64 | libqt6core6, libqt6gui6t64 | libqt6gui6, libqt6widgets6t64 | libqt6widgets6, libqt6network6t64 | libqt6network6, libqt6quick6t64 | libqt6quick6, libqt6quickwidgets6t64 | libqt6quickwidgets6, libqt6webchannel6t64 | libqt6webchannel6, qt6-webengine | libqt6webenginewidgets6
Recommends: konsole | gnome-terminal
Homepage: https://github.com/u0-ani-nya/donsole
Description: 你与 agent 共用的终端，带实时 Live2D 立绘
 donsole 把人和 agent 放进同一个 pty：agent 可以执行命令、读输出、
 抓屏幕、注入按键，用户在同一块屏幕上看着。
 .
 自带 Qt6 窗口、内置终端模拟器、在线看板，并内嵌 QtWebEngine 实时渲染
 「大肥鱼」Live2D 立绘：待机盯你、工作低头扫读、思考抬眼歪头、完成脸红举手。
CTRL

printf '#!/bin/sh\nset -e\n[ -x /usr/bin/update-desktop-database ] && update-desktop-database -q /usr/share/applications || true\nexit 0\n' > "$PKG/DEBIAN/postinst"
chmod 755 "$PKG/DEBIAN/postinst"

dpkg-deb --build --root-owner-group "$PKG" "/tmp/donsole_${VER}_amd64.deb"
echo "生成: /tmp/donsole_${VER}_amd64.deb"
rm -rf "$STAGE"
