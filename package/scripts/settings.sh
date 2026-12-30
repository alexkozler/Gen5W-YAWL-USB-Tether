# Shared by the hooks of the package's settings page.
running_service_pid() {
    local IFS='|' id=${PWD##*/}/tether
    set -- $(nemesis service status "$id" 2>/dev/null)  # name|mode|state|pid|...
    [ "$1" = "$id" ] && [ "$3" = running ] && [ "$4" -gt 1 ] 2>/dev/null && echo "$4"
}
