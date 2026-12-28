#!/system/bin/sh
base=$PWD
runtime="$base/runtime"
iface=usbtether0
. "$base/scripts/settings.sh" || exit 1

load_settings
if [ "$tether_enabled" = 1 ] && ! running_service_pid >/dev/null; then
    status='USB tethering service is stopped.'
else
    read_connection_status
fi
echo "status=$status"
