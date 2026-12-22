#!/bin/sh
###
 # @Author: error: error: git config user.name & please set dead value or install git && error: git config user.email & please set dead value or install git & please set dead value or install git
 # @Date: 2023-07-04 10:33:17
 # @LastEditors: error: error: git config user.name & please set dead value or install git && error: git config user.email & please set dead value or install git & please set dead value or install git
 # @LastEditTime: 2024-04-27 14:10:26
 # @FilePath: /two-wire-indoor/build.sh
 # @Description: 这是默认设置,请设置`customMade`, 打开koroFileHeader查看配置 进行设置: https://github.com/OBKoro1/koro1FileHeader/wiki/%E9%85%8D%E7%BD%AE
### 

set -eu

CC="/opt/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi-gcc"
CXX="/opt/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi-g++"

APP_DIR="./upgrade/app"
APP_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SDK_ROOT="${MEIOU_SDK_ROOT:-$APP_ROOT/../AK37E_SDK_V1.05}"
if [ ! -d "$SDK_ROOT" ]; then
	echo "SDK 目录不存在: $SDK_ROOT" >&2
	exit 1
fi
# partition_image.sh 以 $PWD 为基准，这里先固化成绝对路径。
SDK_ROOT=$(CDPATH= cd -- "$SDK_ROOT" && pwd)
cd "$APP_ROOT"

# 同一份源码只有一套 CMake 缓存和打包输入。make_image.sh 另行锁定工程根目录。
exec 8<./src
flock -x 8

# 分段性能计时默认关闭，避免刷串口；排查时显式传入
# CFLAGS="-DPERF_TRACE_VERBOSE=1" 可重新打开。
case " ${CFLAGS:-} " in
	*" -DPERF_TRACE_VERBOSE="*|*" -DPERF_TRACE_VERBOSE "*) ;;
	*) export CFLAGS="-DPERF_TRACE_VERBOSE=0 ${CFLAGS:-}" ;;
esac
rm -rf CMakeFiles
rm -f CMakeCache.txt
cmake ./ -DCMAKE_C_COMPILER=${CC} -DCMAKE_CXX_COMPILER=${CXX}
make clean
make -j16

cp -f ./src/layout/resource/rom.bin ./

# /app/app 是单独挂载的 squashfs，字库与语言表必须跟包一起进去。
# 缺 sat_leo.ttf 会让 lv_obj 的 12 个字号全部初始化失败、界面渲染崩溃，
# 然后 app.sh 的 pidof 检测不到进程，每 5 秒拉起一次，表现为反复重启。
mkdir -p "$APP_DIR/rings" "$APP_DIR/onvif"
cp -f ./ANYKA37E.BIN ./rom.bin "$APP_DIR/"
cp -f ./upgrade/ttf/normal/sat_leo.ttf "$APP_DIR/"
cp -f ./upgrade/language/meiou/language.xls "$APP_DIR/"
cp -f ./upgrade/ring/normal/rings/*.mp3 "$APP_DIR/rings/"
if [ ! -f "$APP_DIR/rings/touch.mp3" ]; then
	cp -f "$SDK_ROOT/rootfs/rootfs/app/app/rings/touch.mp3" "$APP_DIR/rings/"
fi
if [ ! -f "$APP_DIR/onvif/device_infomation.xml" ]; then
	cp -f "$SDK_ROOT/rootfs/rootfs/app/app/onvif/"*.xml "$APP_DIR/onvif/"
fi

for f in ANYKA37E.BIN rom.bin sat_leo.ttf language.xls \
	rings/1.mp3 rings/touch.mp3 onvif/device_infomation.xml; do
	if [ ! -f "$APP_DIR/$f" ]; then
		echo "package check failed: $APP_DIR/$f missing" >&2
		exit 1
	fi
done

# ---- 同步到 SDK 的 rootfs/rootfs/app/app ----
# 这是 SDK 出厂镜像的 app 源目录。不跟 upgrade/app 对齐的话，
# 以后谁跑一次 SDK 自己的 make_image.sh，就会把旧 app 重新打进 app.sqsh4。
SDK_APP="$SDK_ROOT/rootfs/rootfs/app/app"
case "$SDK_APP" in
	*/rootfs/rootfs/app/app) ;;
	*)
		echo "SDK_APP 路径异常，拒绝清理: $SDK_APP" >&2
		exit 1
		;;
esac
rm -rf "$SDK_APP"
mkdir -p "$SDK_APP"
cp -a "$APP_DIR/." "$SDK_APP/"
# make_image.sh 在 rtl8188ftv 方案下会额外补这两个 wifi 脚本，这里保持一致。
WIFI_TYPE=$(awk -F= '/^[[:space:]]*WIFI_TYPE[[:space:]]*=/ {gsub(/[[:space:]]/, "", $2); print $2; exit}' "$SDK_ROOT/config.mk" 2>/dev/null || true)
if [ "$WIFI_TYPE" = "rtl8188ftv" ]; then
	install -m 755 "$SDK_ROOT/rootfs/scripts/wifi/rtl8188.sh" "$SDK_APP/"
	install -m 755 "$SDK_ROOT/rootfs/scripts/wifi/hi3881_reload.sh" "$SDK_APP/"
fi
echo "SDK app 目录已同步: $SDK_APP ($(find "$SDK_APP" -type f | wc -l) 个文件)"

# 生成时间戳 APP 升级包，并在成功后清理同目录的旧包。
MEIOU_SDK_ROOT="$SDK_ROOT" ./upgrade/make_image.sh

# ---- 同步到 SDK，并重建 SAT_ANYKA_3760E.IMG（只含 APP 分区）----
# partition_image.sh app 读的是 $SDK_ROOT/upgrade/platform/app.sqsh4，
# 直接复用刚打好的镜像，不必再跑一遍 SDK 侧的 rootfs/usr 打包。
SDK_PLATFORM="$SDK_ROOT/upgrade/platform"
APP_IMAGE=./upgrade/platform/app.sqsh4
if command -v unsquashfs >/dev/null 2>&1; then
	if ! unsquashfs -cat "$APP_IMAGE" ANYKA37E.BIN | cmp -s - ./ANYKA37E.BIN; then
		echo "app.sqsh4 中的 ANYKA37E.BIN 与本次编译不一致" >&2
		exit 1
	fi
fi
(
	exec 9<"$SDK_PLATFORM"
	flock -x 9
	staged=$(mktemp "$SDK_PLATFORM/.app.sqsh4.XXXXXX")
	trap 'rm -f "$staged"' EXIT
	cp -p "$APP_IMAGE" "$staged"
	cmp "$APP_IMAGE" "$staged"
	mv -f "$staged" "$SDK_PLATFORM/app.sqsh4"
)

( cd "$SDK_ROOT" && ./partition_image.sh app )

IMG="$SDK_ROOT/SAT_ANYKA_3760E.IMG"
python3 - "$IMG" "$APP_IMAGE" <<'PY'
import re
import sys
from pathlib import Path

image, squashfs = map(Path, sys.argv[1:])
payload = squashfs.read_bytes()
with image.open("rb") as stream:
    if (not re.fullmatch(rb"#<upgrade_bin_version=[0-9]{14}>\n", stream.readline(64))
            or stream.readline(128) != f"# File Parttion: APP, 0, {len(payload)}\n".encode()
            or stream.readline(64) != b"# <- this is end of image parttion\n"
            or stream.read() != payload):
        sys.exit(f"{image} 的 APP 分区与本次构建不符")
print(f"{image} 已更新: APP {len(payload)} 字节, 整包 {image.stat().st_size} 字节")
PY
echo "SHA-256（板端进程对应 ANYKA37E.BIN）"
sha256sum "$APP_ROOT/ANYKA37E.BIN" "$IMG"
echo "Done!!!"
