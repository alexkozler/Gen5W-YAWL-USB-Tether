#!/system/bin/sh
. "$PWD/scripts/settings.sh" || exit 1
status='USB tethering service is stopped.'
if running_service_pid >/dev/null && [ -r "$PWD/runtime/status" ]; then read -r status < "$PWD/runtime/status"; fi
echo "status=$status"
