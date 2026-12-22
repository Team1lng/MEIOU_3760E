#!/bin/sh
###
 # @Author: error: error: git config user.name & please set dead value or install git && error: git config user.email & please set dead value or install git & please set dead value or install git
 # @Date: 2024-01-11 08:18:21
 # @LastEditors: error: error: git config user.name & please set dead value or install git && error: git config user.email & please set dead value or install git & please set dead value or install git
 # @LastEditTime: 2024-01-12 15:38:35
 # @FilePath: /AK37E_SDK_V1.05/tools/envtool/build.sh
 # @Description: 这是默认设置,请设置`customMade`, 打开koroFileHeader查看配置 进行设置: https://github.com/OBKoro1/koro1FileHeader/wiki/%E9%85%8D%E7%BD%AE
### 
# MEIOU: 64MiB RAM with the existing product NOR partition layout.
set -e
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work_dir=$(mktemp -d "$script_dir/.env-build.XXXXXX")
trap 'rm -rf "$work_dir"' EXIT
trap 'exit 1' HUP INT TERM
cd "$work_dir"
cp "$script_dir/fw_env.config" ./fw_env.config
dd if=/dev/zero bs=4096 count=1 2>/dev/null | tr '\000' '\377' > env.img
"$script_dir/fw_setenv" -s "$script_dir/env_ak3760e_nor.cfg"
"$script_dir/fw_printenv"
for output_dir in "$script_dir/../burntool" "$script_dir/../../image" "$script_dir/../../upgrade/platform"; do
    cp env.img "$output_dir/env_ak3760e_nor.img"
done
cp env.img "$script_dir/env.img"
