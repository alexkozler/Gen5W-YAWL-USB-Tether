#!/system/bin/sh
# udhcpc supplies the lease through environment variables, never as shell code.
case "$1" in
    bound|renew)
        set -f
        set -- $router
        gateway=$1
        result=$("$TETHER_BASE/bin/usb-tether" --lease "$ip" "$gateway" "$subnet" $dns) || {
            echo 'USB DHCP returned an invalid IPv4 lease'
            rm -f "$TETHER_BASE/runtime/lease"
            exit 1
        }
        echo "$result" > "$TETHER_BASE/runtime/lease.new" &&
            mv "$TETHER_BASE/runtime/lease.new" "$TETHER_BASE/runtime/lease"
        ;;
    deconfig|nak) rm -f "$TETHER_BASE/runtime/lease" ;;
    leasefail) echo 'Waiting for phone DHCP. Enable tethering or unlock and trust the head unit.' ;;
esac
