#!/bin/sh

PATH=$PATH:/bin:/sbin:/usr/bin:/usr/sbin
wifi_lock=/tmp/rtl8188-wifi.lock
wifi_mode=/tmp/rtl8188-wifi.mode

wait_for()
{
    remaining=$1
    shift
    while ! "$@"; do
        [ "$remaining" -gt 0 ] || return 1
        sleep 1
        remaining=$((remaining - 1))
    done
}

# Linux stat field 22 identifies this incarnation of a PID. A zombie cannot hold Wi-Fi.
process_start()
{
    IFS= read -r stat_line < "/proc/$1/stat" || return 1
    set -- ${stat_line##*) }
    [ "$#" -ge 20 ] || return 1
    case "$1" in Z|X|x) return 1 ;; esac
    shift 19
    printf '%s\n' "$1"
}

owner_alive()
{
    lock_pid=${1%%.*}
    lock_start=${1#*.}
    [ "$(process_start "$lock_pid" 2>/dev/null)" = "$lock_start" ]
}

remove_stage()
{
    rm -f "$1/$lock_name/owner.$2"
    rmdir "$1/$lock_name" "$1" 2>/dev/null || :
}

release_lock()
{
    if [ -f "$wifi_lock/owner.$my_id" ]; then
        rm -f "$wifi_lock/owner.$my_id"
        rmdir "$wifi_lock" 2>/dev/null || :
    fi
    [ ! -d "$my_stage" ] || remove_stage "$my_stage" "$my_id"
}

acquire_lock()
{
    for marker in "$wifi_lock"/owner.*.*; do
        [ -f "$marker" ] || continue
        id=${marker##*/owner.}
        owner_alive "$id" && return 1
        # Only remove the observed owner. Another process may already hold the lock.
        rm -f "$marker" || return 1
    done

    # BusyBox 1.30 mv appends the source basename to an existing destination directory.
    # rename(2) replaces an empty legacy lock atomically and refuses a nonempty live lock.
    mv -f "$my_stage/$lock_name" "$lock_parent/" 2>/dev/null || return 1
    rmdir "$my_stage"
}

export_gpio()
{
    if [ ! -d "/sys/class/gpio/gpio$1" ]; then
        printf '%s\n' "$1" > /sys/class/gpio/export ||
            [ -d "/sys/class/gpio/gpio$1" ]
    fi
}

wifi_usb_present()
{
    for device in /sys/bus/usb/devices/*; do
        [ "$(cat "$device/idVendor" 2>/dev/null)" = "0bda" ] &&
            [ "$(cat "$device/idProduct" 2>/dev/null)" = "f179" ] && return 0
    done
    return 1
}

ensure_driver()
{
    if [ ! -d /sys/module/rtl8188ftv ]; then
        # GPIO83 enables the USB module at a low level. USB enumeration is asynchronous.
        export_gpio 83 && echo low > /sys/class/gpio/gpio83/direction || return 1
        modprobe cfg80211 || return 1
        modprobe usb-common || return 1
        modprobe usbcore || return 1
        if [ ! -d /sys/module/ak_hcd ]; then
            insmod /usr/modules/ak_hcd.ko || return 1
        fi
        if ! wait_for 10 wifi_usb_present; then
            echo "RTL8188FTV: USB device 0bda:f179 did not enumerate" >&2
            return 1
        fi
        if ! insmod /usr/modules/rtl8188ftv.ko; then
            echo "RTL8188FTV: driver load failed" >&2
            return 1
        fi
    fi

    if ! wait_for 8 test -d /sys/class/net/wlan0; then
        echo "RTL8188FTV: wlan0 did not appear" >&2
        return 1
    fi
}

wlan_pids()
{
    pgrep -f "^([^[:space:]]*/)?$1[[:space:]].*-i[[:space:]]+wlan0([[:space:]]|$)"
}

supplicant_stopped()
{
    ! wlan_pids wpa_supplicant >/dev/null
}

stop_supplicant()
{
    pids=$(wlan_pids wpa_supplicant)
    if [ -n "$pids" ]; then
        printf '%s\n' "$pids" | xargs -r kill 2>/dev/null
        if ! wait_for 3 supplicant_stopped; then
            echo "RTL8188FTV: wlan0 supplicant did not stop" >&2
            return 1
        fi
    fi
}

stop_station()
{
    wlan_pids udhcpc | xargs -r kill 2>/dev/null
    stop_supplicant
}

stop_ap()
{
    killall udhcpd hostapd 2>/dev/null || :
}

start_station()
{
    if [ "$1" = "boot" ]; then
        action=ping
        reply=PONG
    else
        action=reassociate
        reply=OK
    fi
    if [ "$(wpa_cli -i wlan0 "$action" 2>/dev/null)" != "$reply" ]; then
        stop_supplicant || return 1
        wpa_supplicant -Dnl80211 -i wlan0 -c /etc/config/wpa_supplicant.conf -B || return 1
    fi

    dhcp_pids=$(wlan_pids udhcpc)
    if [ -n "$dhcp_pids" ]; then
        printf '%s\n' "$dhcp_pids" | xargs -r kill -USR1 2>/dev/null
    else
        udhcpc -i wlan0 </dev/null &
    fi
}

case "$1" in
    boot|recover|ap|sta|stop) ;;
    *)
        echo "Usage: $0 boot|recover|ap|sta|stop" >&2
        exit 1
        ;;
esac
birth=$(process_start "$$") || exit 1
my_id=$$.$birth
lock_name=${wifi_lock##*/}
lock_parent=${wifi_lock%/*}
my_stage=$wifi_lock.stage.$my_id

# A SIGKILL before publication can leave only a private directory, never an ownerless lock.
for stage in "$wifi_lock".stage.*.*; do
    [ -d "$stage" ] || continue
    id=${stage##*.stage.}
    owner_alive "$id" || remove_stage "$stage" "$id"
done
mkdir "$my_stage" || exit 1
trap 'release_lock' 0
trap 'exit 1' HUP INT TERM
mkdir "$my_stage/$lock_name" && : > "$my_stage/$lock_name/owner.$my_id" || exit 1
case "$1" in
    boot|recover)
        acquire_lock || exit 0
        ;;
    *)
        if ! wait_for 30 acquire_lock; then
            echo "RTL8188FTV: another Wi-Fi operation is still running" >&2
            exit 1
        fi
        ;;
esac

case "$1" in
    boot|recover)
        # GPIO26 is high on the Wi-Fi board and low on the SE board.
        export_gpio 26 || exit 1
        [ "$(cat /sys/class/gpio/gpio26/value 2>/dev/null)" = "1" ] || exit 0
        [ ! -e "$wifi_mode" ] || exit 0
        ensure_driver && start_station "$1"
        ;;
    sta)
        rm -f "$wifi_mode" || exit 1
        ensure_driver || exit 1
        stop_ap
        start_station "$1"
        ;;
    ap)
        ensure_driver || exit 1
        echo ap > "$wifi_mode" || exit 1
        stop_station || exit 1
        stop_ap
        ifconfig wlan0 172.14.10.1 up || exit 1
        mkdir -p /var/lib/misc/ && touch /var/lib/misc/udhcpd.leases || exit 1
        rm -f /dev/random
        ln -s /dev/urandom /dev/random
        udhcpd /etc/config/udhcpd.conf -S &&
            hostapd /etc/config/hostapd.conf -B
        ;;
    stop)
        echo stop > "$wifi_mode" || exit 1
        stop_station || exit 1
        stop_ap
        if [ -d /sys/class/net/wlan0 ]; then
            ifconfig wlan0 down
        fi
        ;;
esac
