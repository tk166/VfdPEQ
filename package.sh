#!/bin/bash
# VfdPEQ 打包：组装 .app bundle 并生成 DMG 安装镜像
# 用法: ./package.sh [--build] [version]
#   --build  一键重新编译全部组件（driver → engine → gui）再打包
#   （不带 --build 则直接使用现有构建产物）
set -e

BUILD=0
VERSION="0.3.2"
for arg in "$@"; do
    case "$arg" in
        --build) BUILD=1 ;;
        *) VERSION="$arg" ;;
    esac
done
APP="VfdPEQ.app"
DMG="VfdPEQ-$VERSION.dmg"
ROOT="$(cd "$(dirname "$0")" && pwd)"

# ---- 可选：全组件重新编译（--build）----
if [ "$BUILD" = "1" ]; then
    echo "==== building all components ===="
    (cd "$ROOT/driver" && rm -rf build && make)   || { echo "driver build failed"; exit 1; }
    (cd "$ROOT/engine" && rm -rf build && make)   || { echo "engine build failed"; exit 1; }
    (cd "$ROOT/gui"     && rm -rf build && make)  || { echo "gui build failed";     exit 1; }
    echo "==== build done ===="
fi

# 前置检查
for b in "$ROOT/gui/build/peq_gui" "$ROOT/engine/build/peq_engine" "$ROOT/driver/build/VfdPEQ.driver"; do
    [ -e "$b" ] || { echo "ERROR: missing $b (run make first)"; exit 1; }
done

pkill -f 'build/peq_gui$' 2>/dev/null || true
pkill -f 'build/peq_engine$' 2>/dev/null || true
sleep 1

# ---- 组装 .app ----
rm -rf "$ROOT/$APP"
mkdir -p "$APP/Contents/MacOS" \
         "$APP/Contents/Resources/assets/status-png" \
         "$APP/Contents/Resources/scripts"

# 主程序与引擎
cp "$ROOT/gui/build/peq_gui"      "$APP/Contents/MacOS/peq_gui"
cp "$ROOT/engine/build/peq_engine" "$APP/Contents/MacOS/VfdPEQengine"

# 驱动 bundle（随 app 分发，首次启动时按需安装）
cp -R "$ROOT/driver/build/VfdPEQ.driver" "$APP/Contents/MacOS/VfdPEQ.driver"

# 资源
# 首启种子配置：优先用 assets/vfdpeq-default.conf（出厂预设，随仓库走）；
# 老工作区没有它时退回 engine/peq.conf（本地开发配置，不保证中性）。
SEED="$ROOT/assets/vfdpeq-default.conf"
[ -f "$SEED" ] || SEED="$ROOT/engine/peq.conf"
echo "seed conf: $SEED"
cp "$SEED"                        "$APP/Contents/Resources/vfdpeq.conf"
cp "$ROOT/assets/vfdpeq-logo.icns" "$APP/Contents/Resources/"
cp -R "$ROOT/assets/status-png/"  "$APP/Contents/Resources/assets/status-png/"
cp "$ROOT/scripts/install.sh" "$ROOT/scripts/uninstall.sh" "$APP/Contents/Resources/scripts/"

# Info.plist
cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>              <string>VfdPEQ</string>
    <key>CFBundleDisplayName</key>       <string>VfdPEQ</string>
    <key>CFBundleIdentifier</key>        <string>dev.vfdpeq.gui</string>
    <key>CFBundleExecutable</key>        <string>peq_gui</string>
    <key>CFBundleIconFile</key>          <string>vfdpeq-logo</string>
    <key>CFBundleShortVersionString</key><string>$VERSION</string>
    <key>CFBundleVersion</key>           <string>$VERSION</string>
    <key>CFBundlePackageType</key>       <string>APPL</string>
    <key>LSMinimumSystemVersion</key>    <string>12.0</string>
    <key>NSHighResolutionCapable</key>   <true/>
    <key>NSMicrophoneUsageDescription</key> <string>VfdPEQ needs to receive system audio through its virtual device for EQ processing. No real microphone is accessed.</string>
    <key>NSSupportsAutomaticGraphicsSwitching</key> <true/>
</dict>
</plist>
PLIST
echo -n "APPL????" > "$APP/Contents/PkgInfo"

# ---- 发布门禁：最低系统版本 ----
# 踩过的坑：-mmacosx-version-min 只加在编译行、没加在链接行时，.o 是 12.0 而最终
# 二进制被 ld 写成 SDK 默认（例：26.0）⇒ macOS 15 直接报"不能与此版本的 macOS 配合使用"，
# 而 Info.plist 里的 LSMinimumSystemVersion 完全挡不住（LaunchServices 看 Mach-O 的 minos）。
echo "==== checking minimum OS version ===="
MINOS_DECL="12.0"
FAILED=0
for b in "$APP/Contents/MacOS/peq_gui" "$APP/Contents/MacOS/VfdPEQengine" \
         "$APP/Contents/MacOS/VfdPEQ.driver/Contents/MacOS/VfdPEQ"; do
    [ -e "$b" ] || continue
    M=$(vtool -show-build "$b" 2>/dev/null | awk '/minos/{print $2; exit}')
    printf '  %-56s minos %s\n' "$(basename "$b")" "${M:-?}"
    # 只要 minos 比声明值高就是发布事故（按主次版本号比较，忽略补丁位）
    if [ -n "$M" ] && [ "$(printf '%s\n%s\n' "$MINOS_DECL" "$M" | sort -t. -k1,1n -k2,2n | head -1)" != "$MINOS_DECL" ]; then
        echo "  ERROR: $b requires macOS $M > declared $MINOS_DECL" >&2
        FAILED=1
    fi
done
if [ "$FAILED" = "1" ]; then
    echo "ERROR: minimum OS version check failed (see above)." >&2
    echo "       fix: pass -mmacosx-version-min=$MINOS_DECL to the *link* line too (Makefiles)." >&2
    exit 1
fi
grep -q "<string>$MINOS_DECL</string>" "$APP/Contents/Info.plist" \
    || { echo "ERROR: LSMinimumSystemVersion != $MINOS_DECL" >&2; exit 1; }
echo "  LSMinimumSystemVersion = $MINOS_DECL  (ok)"

# 签名（ad-hoc）
codesign -s - --force --deep "$APP" 2>/dev/null || codesign -s - --force "$APP"

echo "Built $APP"
# ---- DMG：Applications 快捷方式 + 一键卸载脚本 ----
DMG_STAGING="$ROOT/.dmg_stage"
rm -rf "$DMG_STAGING"; mkdir -p "$DMG_STAGING"
cp -R "$ROOT/$APP" "$DMG_STAGING/"
ln -s /Applications "$DMG_STAGING/Applications"
cp "$ROOT/scripts/uninstall.command" "$DMG_STAGING/Uninstall VfdPEQ.command"
chmod +x "$DMG_STAGING/Uninstall VfdPEQ.command"
hdiutil create -volname "VfdPEQ $VERSION" -srcfolder "$DMG_STAGING" -ov -format UDZO "$ROOT/$DMG" 2>&1 | tail -1
rm -rf "$DMG_STAGING"
echo "DMG: $ROOT/$DMG ($(du -h "$DMG" | cut -f1))"
