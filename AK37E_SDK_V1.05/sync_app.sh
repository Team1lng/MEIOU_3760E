#!/bin/bash
# ============================================================================
# sync_app.sh —— 把 1COM-Indoor 的 app 产物同步进本 SDK 的 APP 分区目录
#
# 用途：本 SDK 不再使用 rootfs/rootfs/app/app 里的旧 app（2025-05-10 那版），
#       统一以 1COM-Indoor/upgrade/app 为准，同步后用 make_image.sh 一次打包。
#
# 用法：
#   ./sync_app.sh                        # 默认源 = ../1COM-Indoor/upgrade/app
#   ./sync_app.sh /path/to/upgrade/app   # 指定其它源目录
#
# 行为：
#   1) 把当前 APP 目录完整备份到 _bak_app/<时间戳>/（可随时回滚）
#   2) 完全镜像源目录（先删后拷，避免新旧资源混杂，如 rings/*.mp3）
#   3) 从 SDK Wi-Fi 脚本源安装 RTL8188FTV 的 APP 恢复入口
#   4) 打印结果与体积，供 APP 分区容量核对
# ============================================================================

set -e

SDK_ROOT=$(cd "$(dirname "$0")" && pwd)
APP_SRC=${1:-$SDK_ROOT/../1COM-Indoor/upgrade/app}
APP_DST=$SDK_ROOT/rootfs/rootfs/app/app
STAMP=$(date +%Y%m%d_%H%M%S)
BAK=$SDK_ROOT/_bak_app/$STAMP

echo "SDK_ROOT = $SDK_ROOT"
echo "APP_SRC  = $APP_SRC"
echo "APP_DST  = $APP_DST"
echo

if [ ! -d "$APP_SRC" ]; then
    echo "错误：源目录不存在：$APP_SRC"
    exit 1
fi
if [ ! -f "$APP_SRC/ANYKA37E.BIN" ]; then
    echo "错误：$APP_SRC 里没有 ANYKA37E.BIN，请确认这是 app 工程的 upgrade/app 目录"
    exit 1
fi

# --- 1) 备份现有 APP 目录 -------------------------------------------------
mkdir -p "$BAK"
if [ -d "$APP_DST" ]; then
    cp -a "$APP_DST/." "$BAK/" 2>/dev/null || true
    echo "已备份现有 app  ->  $BAK"
else
    echo "提示：$APP_DST 不存在，跳过备份"
fi

# --- 2) 完全镜像 ----------------------------------------------------------
rm -rf "$APP_DST"
mkdir -p "$APP_DST"
cp -a "$APP_SRC/." "$APP_DST/"
echo "已镜像  $APP_SRC  ->  $APP_DST"

# --- 3) 安装 APP 可独立使用的 RTL8188FTV 脚本 ----------------------------
if [ "$(awk -F= '/^WIFI_TYPE[[:space:]]*=/ {gsub(/[[:space:]]/, "", $2); print $2}' "$SDK_ROOT/config.mk")" = "rtl8188ftv" ]; then
    install -m 755 "$SDK_ROOT/rootfs/scripts/wifi/rtl8188.sh" "$APP_DST/rtl8188.sh"
    install -m 755 "$SDK_ROOT/rootfs/scripts/wifi/hi3881_reload.sh" "$APP_DST/hi3881_reload.sh"
fi

# --- 4) 结果 --------------------------------------------------------------
echo
echo "=== 同步后的 APP 目录 ==="
ls -l "$APP_DST"
echo
RAW=$(du -sb "$APP_DST" | cut -f1)
echo "未压缩体积 : $RAW 字节"
echo "APP 分区上限: 5120000 字节（5000K），需等 squashfs 压缩后再核对"
echo
echo "=== 下一步 ==="
echo "  ./make_image.sh                          # 重新生成 root/usr/app 三个 sqsh4"
echo "  stat -c%s upgrade/platform/app.sqsh4     # 必须 <= 5120000"
echo "  ./partition_image.sh                     # 交互里 APP 选 y"
echo
echo "回滚：cp -a $BAK/. rootfs/rootfs/app/app/"
