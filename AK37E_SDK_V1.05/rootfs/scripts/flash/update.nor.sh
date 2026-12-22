#!/bin/sh
# Compatibility command for the factory-installed manifest updater.
# Payloads and scripts unpacked by an older firmware are never flashed here.
if [ "$#" != 2 ]; then
    echo "Use update.sh app|sd /absolute/path/to/SAT_ANYKAOS_package" >&2
    exit 1
fi
exec /sbin/meiou-upgrade-launch "$1" "$2"
