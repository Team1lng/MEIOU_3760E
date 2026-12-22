#!/bin/bash
set -e -o pipefail

TARGET_DIR="$PWD"
UPGRADE_IMAGE_DIR="$TARGET_DIR/upgrade/platform"
uboot_image="$UPGRADE_IMAGE_DIR/u-boot.bin"
env_image="$UPGRADE_IMAGE_DIR/env_ak3760e_nor.img"
dtb_image="$UPGRADE_IMAGE_DIR/EVB_CBDM_AK3760E_V1.0.1.dtb"
uart_output="$TARGET_DIR/tools/uart_burntool1.05/platform/uart_uboot.bin"

# Preserve the current product NOR offsets: ENV 0x7d000, DTB 0x7f000.
uboot_part_size=$((0x7d000))
dtb_part_size=$((0x13000))
uboot_image_size=$(stat -c %s "$uboot_image")
dtb_image_size=$(stat -c %s "$dtb_image")
env_image_size=$(stat -c %s "$env_image")
if [ "$uboot_image_size" -lt 512 ] || [ "$uboot_image_size" -gt "$uboot_part_size" ] ||
   [ "$dtb_image_size" -le 0 ] || [ "$dtb_image_size" -gt "$dtb_part_size" ] ||
   [ "$env_image_size" -ne 4096 ]; then
    echo "U-Boot/DTB exceeds its NOR partition, or ENV is not 4096 bytes" >&2
    exit 1
fi

work_dir=$(mktemp -d "$TARGET_DIR/.uart-image.XXXXXX")
trap 'rm -rf "$work_dir"' EXIT
trap 'exit 1' HUP INT TERM
uart_bin_name="$work_dir/uart_uboot.bin"
python3 "$TARGET_DIR/tools/burntool/make_boot_header.py" \
    "$TARGET_DIR/tools/burntool/boot_tool.bin" "$uboot_image" "$uart_bin_name"
dd if="$uboot_image" bs=512 skip=1 >> "$uart_bin_name"

# A zero-length gap must append no bytes. Stream padding without expanding seq.
head -c "$((uboot_part_size - uboot_image_size))" /dev/zero | tr '\000' '\377' >> "$uart_bin_name"
cat "$env_image" "$env_image" "$dtb_image" >> "$uart_bin_name"
head -c "$((dtb_part_size - dtb_image_size))" /dev/zero | tr '\000' '\377' >> "$uart_bin_name"

chmod 644 "$uart_bin_name"
mv -f "$uart_bin_name" "$uart_output"
sync
