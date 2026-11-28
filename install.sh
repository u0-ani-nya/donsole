#!/usr/bin/env bash
# 安装 donsole：把本目录注册成 DSH 技能，并把可执行文件链到 PATH。
#
#   ./install.sh            # 软链接（推荐：改本目录即刻生效）
#   ./install.sh --copy     # 复制一份，脱离本目录
#   ./install.sh --uninstall
set -euo pipefail

SRC=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DSH_HOME_DIR="${DSH_HOME:-$HOME/.dsh}"
SKILLS_DIR="$DSH_HOME_DIR/skills"
DEST="$SKILLS_DIR/donsole"
BIN_DIR="${DONSOLE_BIN_DIR:-$HOME/.local/bin}"
LINK="$BIN_DIR/donsole"

MODE="link"
for arg in "$@"; do
  case "$arg" in
    --copy) MODE="copy" ;;
    --uninstall) MODE="uninstall" ;;
    -h|--help)
      sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "未知参数: $arg" >&2; exit 2 ;;
  esac
done

if [[ ! -f "$SRC/bin/donsole" ]]; then
  echo "找不到 $SRC/bin/donsole，请在 donsole 源码目录里运行" >&2
  exit 1
fi

if [[ $MODE == uninstall ]]; then
  rm -f "$LINK"
  if [[ -L $DEST ]]; then rm -f "$DEST"; elif [[ -d $DEST ]]; then rm -rf "$DEST"; fi
  echo "已卸载 donsole（技能目录与 $LINK）"
  exit 0
fi

mkdir -p "$SKILLS_DIR" "$BIN_DIR"

if [[ $MODE == copy ]]; then
  rm -rf "$DEST"
  mkdir -p "$DEST"
  cp -R "$SRC/bin" "$SRC/src" "$SRC/tests" "$SRC/tools" "$SRC/docs" "$SRC/SKILL.md" "$SRC/README.md" "$SRC/build.sh" "$DEST/"
else
  rm -rf "$DEST"
  ln -s "$SRC" "$DEST"
fi

chmod +x "$DEST/bin/donsole"
ln -sfn "$DEST/bin/donsole" "$LINK"

echo "技能目录: $DEST"
echo "命令:     $LINK"
case ":$PATH:" in
  *":$BIN_DIR:"*) ;;
  *) echo "提示: $BIN_DIR 不在 PATH 里，可把它加入 PATH，或直接用绝对路径调用。" ;;
esac
echo
echo "试试:  cd 你的项目 && donsole"
