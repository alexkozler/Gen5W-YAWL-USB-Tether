# Shared by the service and the NEMESIS package settings hooks.
package_id=${base##*/}
settings_file="/data/nemesis/settings/$package_id"

load_settings() {
    tether_enabled=1
    store_enabled=1
    [ -r "$settings_file" ] || return 0
    while IFS= read -r line; do
        case "$line" in
            enabled=0) tether_enabled=0 ;;
            store-route=0) store_enabled=0 ;;
        esac
    done < "$settings_file"
}

read_connection_status() {
    if [ "$tether_enabled" = 0 ]; then
        status='USB tethering is off.'
    elif [ ! -e "/sys/class/net/$iface" ]; then
        status='Waiting for a USB tethering connection.'
    elif [ ! -f "$runtime/lease" ]; then
        status='USB detected. Waiting for an IPv4 lease.'
    elif [ ! -f "$runtime/dns" ]; then
        status='Configuring IPv4 routing.'
    elif [ -f "$runtime/published" ]; then
        status='IPv4 active. Store route published.'
    elif [ "$store_enabled" = 0 ]; then
        status='IPv4 active. Store route is off.'
    elif [ -f "$runtime/store-dns-failed" ]; then
        status='USB connected. DNS over USB did not answer.'
    else
        status='IPv4 active. Store route unavailable.'
    fi
}

running_service_pid() {
    local service mode state pid
    IFS='|' read -r service mode state pid <<EOF
$(nemesis service status "$package_id/tether" 2>/dev/null)
EOF
    [ "$service" = "$package_id/tether" ] && [ "$state" = running ] || return 1
    case "$pid" in ''|*[!0-9]*) return 1 ;; esac
    [ "$pid" -gt 1 ] || return 1
    echo "$pid"
}
