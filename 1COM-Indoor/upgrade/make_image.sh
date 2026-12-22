#!/bin/sh
set -eu
upgrade_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
app_dir=$(CDPATH= cd -- "$upgrade_dir/.." && pwd)
sdk_dir=${MEIOU_SDK_ROOT:-$app_dir/../AK37E_SDK_V1.05}
# 同一输出目录共用 app.sqsh4，生成和清理须一起串行执行。
exec 9<"$app_dir"
flock -x 9
build_time=$(date +%Y%m%d%H%M%S)
version=${MEIOU_UPGRADE_VERSION:-$build_time}
# 文件名精确到分钟。显式时间戳沿用指定时间，命名版本使用本次构建时间。
minute=${build_time%??}
case "$version" in
    *[!0-9]*) ;;
    ????????????) minute=$version ;;
    ??????????????) minute=${version%??} ;;
esac
mkdir -p "$upgrade_dir/platform"
# SquashFS already compresses the payload; no outer tar/gzip copy is needed.
app_source=$upgrade_dir/app
app_stage=
if [ -f "$sdk_dir/config.mk" ] && [ "$(awk -F= '/^[[:space:]]*WIFI_TYPE[[:space:]]*=/ {gsub(/[[:space:]]/, "", $2); print $2; exit}' "$sdk_dir/config.mk")" = rtl8188ftv ]; then
    app_stage=$(mktemp -d "${TMPDIR:-/tmp}/meiou-app.XXXXXX")
    trap 'rm -rf "$app_stage"' 0
    trap 'exit 1' HUP INT TERM
    cp -a "$app_source/." "$app_stage/"
    install -m 755 "$sdk_dir/rootfs/scripts/wifi/rtl8188.sh" "$app_stage/rtl8188.sh"
    install -m 755 "$sdk_dir/rootfs/scripts/wifi/hi3881_reload.sh" "$app_stage/hi3881_reload.sh"
    app_source=$app_stage
fi
"$upgrade_dir/tools/mksquashfs" "$app_source" "$upgrade_dir/platform/app.sqsh4" -noappend -comp xz -b 32768 -all-root
# 字库/语言表缺一个，设备就会开机即崩并 5 秒重启一次，宁可不组包。
python3 "$upgrade_dir/tools/check_squashfs.py" "$upgrade_dir/platform/app.sqsh4"
if [ -n "$app_stage" ]; then
    rm -rf "$app_stage"
    trap - 0 HUP INT TERM
fi
output="$app_dir/SAT_3760E_$minute"
python3 "$sdk_dir/upgrade/meiou/build_package.py" \
    --kind app --version "$version" --input-dir "$upgrade_dir/platform" \
    --output "$output"

# 新包落盘后再清理。新文件名按分钟识别，旧前缀还支持历史命名版本。
for previous in "$app_dir"/SAT_3760E_* "$app_dir"/SAT_ANYKAOS_*; do
    if [ "$previous" = "$output" ] || [ -L "$previous" ] || [ ! -f "$previous" ]; then
        continue
    fi
    if head -c 4096 "$previous" | LC_ALL=C MEIOU_PACKAGE_NAME="${previous##*/}" awk '
        BEGIN {
            suffix = ENVIRON["MEIOU_PACKAGE_NAME"]
            legacy = sub(/^SAT_ANYKAOS_/, "", suffix)
            if (!legacy) sub(/^SAT_3760E_/, "", suffix)
            timestamp = suffix ~ /^[0-9]+$/ && length(suffix) == (legacy ? 14 : 12)
        }
        NR == 1 { manifest = ($0 == "MEIOU-UPGRADE 1") }
        $0 == "kind app" { app = 1 }
        $1 == "version" && NF == 2 {
            if (legacy)
                matches = ($0 == "version " suffix)
            else if ($2 ~ /^[0-9]+$/ && (length($2) == 12 || length($2) == 14))
                matches = timestamp && suffix == substr($2, 1, 12)
            else
                matches = timestamp
        }
        $0 == "END" { exit }
        END {
            if (manifest) exit !(app && matches)
            exit !timestamp
        }
    '; then
        rm -f -- "$previous"
    fi
done
