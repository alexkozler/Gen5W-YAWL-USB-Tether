#!/system/bin/sh
export PATH=/data/nemesis/bin:/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
export TETHER_BASE=/data/nemesis/apps/nemesis.usb.tether
base=$TETHER_BASE
runtime="$base/runtime"
usb="$base/bin/usb-tether"
dhcp="$base/bin/udhcpc"
mux="$base/bin/usbmuxd"
network="$base/scripts/network.sh"
iface=usbtether0
. "$base/scripts/settings.sh" || exit 1
set -f
umask 077

stop_child() {
    if [ -n "$1" ]; then
        kill "$1" 2>/dev/null
        wait "$1" 2>/dev/null
    fi
}

cleanup_link() {
    stop_child "$dhcp_pid"
    dhcp_pid=
    stop_child "$link_pid"
    link_pid=
    rm -f "$runtime/lease" "$runtime/lease.new"
    /system/bin/sh "$network" "$base" down
}

finish() {
    trap '' TERM INT USR1
    stop_child "$idle_pid"
    cleanup_link
    stop_child "$mux_pid"
    exit 0
}

refresh_settings() {
    [ "$settings_dirty" = 1 ] || return 0
    settings_dirty=0
    load_settings
}

settings_changed() {
    settings_dirty=1
    if [ -n "$idle_pid" ]; then kill "$idle_pid" 2>/dev/null; fi
}

report_status() {
    [ -r "$settings_file" ] || return 0
    read_connection_status
    [ "$status" != "$last_status" ] || return 0
    if nemesis setting set --quiet "$package_id" status "$status" >/dev/null 2>&1; then
        last_status=$status
    fi
}

publish_store_route() {
    /system/bin/sh "$network" "$base" publish "$1" "$2"
    case "$?" in
        0) publication_retry=0 ;;
        1) active=reload ;;
        2) publication_retry=5 ;;
    esac
}

trap finish TERM INT
trap settings_changed USR1
settings_dirty=1
mkdir -p "$runtime" "$base/pairing" || exit 1
chmod 0700 "$runtime" "$base/pairing" || exit 1
chmod 0755 "$usb" "$dhcp" "$mux" "$base/scripts/lease.sh" || exit 1
while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 2; done
echo 'YAWL USB Tether 0.1.6 ready.'

while :; do
    if ! /system/bin/sh "$network" "$base" down; then sleep 5; continue; fi
    refresh_settings
    report_status
    if [ "$tether_enabled" = 0 ]; then
        stop_child "$mux_pid"
        mux_pid=
        # A settings notification wakes a disabled service without USB polling.
        sleep 3600 &
        idle_pid=$!
        if [ "$settings_dirty" = 1 ]; then kill "$idle_pid" 2>/dev/null; fi
        wait "$idle_pid" 2>/dev/null
        idle_pid=
        continue
    fi
    if "$usb" --apple-present; then
        if [ -z "$mux_pid" ] || ! kill -0 "$mux_pid" 2>/dev/null; then
            stop_child "$mux_pid"
            # usbmuxd handles the ordinary iOS Trust prompt and host pairing.
            socket="$runtime/usbmuxd"
            export USBMUXD_SOCKET_ADDRESS="UNIX:$socket"
            export USBMUXD_DEFAULT_DEVICE_MODE=0
            "$mux" -S "$socket" -P "$runtime/usbmuxd.pid" -C "$base/pairing" &
            mux_pid=$!
        fi
    elif [ -n "$mux_pid" ]; then
        stop_child "$mux_pid"
        mux_pid=
    fi

    if [ -e "/sys/class/net/$iface" ]; then
        echo "YAWL USB Tether is waiting for the existing $iface interface to be released."
        sleep 8
        continue
    fi
    "$usb" --link "$runtime/probe-flow" &
    link_pid=$!
    while kill -0 "$link_pid" 2>/dev/null && [ ! -e "/sys/class/net/$iface" ]; do
        refresh_settings
        [ "$tether_enabled" = 1 ] || break
        sleep 1
    done
    refresh_settings
    if [ "$tether_enabled" = 1 ] && kill -0 "$link_pid" 2>/dev/null && [ -e "/sys/class/net/$iface" ]; then
        "$dhcp" -f -i "$iface" -s "$base/scripts/lease.sh" -p "$runtime/udhcpc.pid" -t 3 -T 3 -A 8 &
        dhcp_pid=$!
        active=
        checks=0 publication_retry=0
        while kill -0 "$link_pid" 2>/dev/null && kill -0 "$dhcp_pid" 2>/dev/null &&
              [ -e "/sys/class/net/$iface" ]; do
            previous_store=$store_enabled
            refresh_settings
            [ "$tether_enabled" = 1 ] || break
            if [ "$store_enabled" != "$previous_store" ]; then
                checks=4 publication_retry=0
                if [ "$store_enabled" = 0 ] && ! /system/bin/sh "$network" "$base" unpublish; then
                    active=reload
                fi
            fi
            lease=$(cat "$runtime/lease" 2>/dev/null)
            checks=$(( (checks + 1) % 5 ))
            if [ -n "$active" ] && [ "$lease" = "$active" ] && [ "$checks" = 0 ]; then
                set -- $active
                if ! /system/bin/sh "$network" "$base" live "$1" "$2"; then
                    active=reload
                elif [ "$store_enabled" = 1 ]; then
                    if [ -f "$runtime/published" ] || [ "$publication_retry" = 0 ]; then
                        publish_store_route "$1" "$2"
                    else
                        publication_retry=$((publication_retry - 1))
                    fi
                fi
            fi
            if [ "$lease" != "$active" ]; then
                if /system/bin/sh "$network" "$base" down; then
                    active=
                    if [ -n "$lease" ] && /system/bin/sh "$network" "$base" up $lease; then
                        active=$lease
                        if [ "$store_enabled" = 1 ]; then
                            set -- $active
                            publish_store_route "$1" "$2"
                        fi
                    elif [ -n "$lease" ]; then
                        /system/bin/sh "$network" "$base" down
                        sleep 5
                    fi
                fi
            fi
            report_status
            sleep 2
        done
        echo 'YAWL USB Tether link ended.'
    fi
    cleanup_link
    report_status
    [ "$tether_enabled" = 0 ] || sleep 3
done
