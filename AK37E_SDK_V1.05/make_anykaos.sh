#!/bin/sh
set -eu
sdk_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
name=${1:-SAT_ANYKAOS_$(date +%Y%m%d%H%M%S)}
case "$name" in SAT_ANYKAOS_*) ;; *) echo "Invalid system package name" >&2; exit 1 ;; esac
case "$name" in *[!A-Za-z0-9_.-]*) echo "Invalid system package name" >&2; exit 1 ;; esac
# Field system packages intentionally preserve UBOOT/ENV/ENVBK/CONFIG/DATA.
exec 9<"$sdk_dir/upgrade/platform"
flock -s 9
exec python3 "$sdk_dir/upgrade/meiou/build_package.py" \
    --kind system --version "${MEIOU_UPGRADE_VERSION:-$(date +%Y%m%d%H%M%S)}" \
    --input-dir "$sdk_dir/upgrade/platform" --output "$sdk_dir/$name"
