#!/system/bin/sh
# A stopped service reads the settings when it starts.
. "$PWD/scripts/settings.sh" || exit 1
case "$1" in enabled|store-route|iphone) pid=$(running_service_pid) || exit 0; kill -USR1 "$pid" ;; esac
