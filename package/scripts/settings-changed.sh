#!/system/bin/sh
base=$PWD
. "$base/scripts/settings.sh" || exit 1

case "$1" in
    enabled|store-route)
        # A manually stopped service will read the latest settings when started.
        pid=$(running_service_pid) || exit 0
        if ! kill -USR1 "$pid" 2>/dev/null; then
            echo 'The USB tethering service is applying the setting at its next start.'
            exit 1
        fi
        ;;
esac
