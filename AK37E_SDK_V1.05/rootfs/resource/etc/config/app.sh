#!/bin/sh
# Factory-installed supervisor; field updates preserve CONFIG and user data.
mount_sd_card()
{
    if /bin/busybox awk '$2 == "/mnt/tf" { found=1 } END { exit !found }' /proc/mounts; then
        return 0
    fi
    mkdir -p /mnt/tf || return 1
    if [ -b /dev/mmcblk0p1 ]; then
        mount /dev/mmcblk0p1 /mnt/tf
    elif [ -b /dev/mmcblk0 ]; then
        mount /dev/mmcblk0 /mnt/tf
    fi
}

mount_sd_card || echo "SD mount failed; existing application remains available" >&2
/sbin/meiou-sd-upgrade || echo "SD upgrade rejected; no automatic fallback" >&2
while :; do
    if [ -d /tmp/meiou-upgrade.lock ]; then
        sleep 1
    elif /bin/busybox pidof ANYKA37E.BIN >/dev/null; then
        sleep 1
    elif [ -x /app/app/ANYKA37E.BIN ]; then
        /app/app/ANYKA37E.BIN &
        sleep 5
    else
        echo "Application is missing" >&2
        exit 1
    fi
done
