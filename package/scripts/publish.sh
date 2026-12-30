# SPDX-License-Identifier: AGPL-3.0-only
# Sourced by network.sh. The main-default publication follows YAWL AA Tunnel's
# fallback-table approach. The phone gateway, resolver and TAP belong to USB Tether.
fallback_table=202
fallback_pref=32765
modem_pref=17708
modem_chain=NTETH_MGR
modem_patterns='rmnet+ ccmni+ pdp+ ppp+ wwan+ qmi+ cdma+ uwbr+'

read_table() {
    local listing
    if listing=$(ip -4 route show table "$1" 2>&1); then
        echo "$listing"
    else
        case "$listing" in *'FIB table does not exist'*) return 0 ;; *) echo "$listing" >&2; return 1 ;; esac
    fi
}

forget_publication() {
    rm -f "$state/published" "$state/publication" "$state/publication.new" "$state/stock-main" "$state/stock-rules" \
        "$state/fallback-routes" "$state/modem-sources" \
        "$state/guard4-mangle" "$state/guard4-filter" "$state/guard6-mangle" "$state/guard6-filter"
}

read_stock_main() {
    local listing line
    listing=$(ip -4 route show table main) || return 1
    while IFS= read -r line; do
        case "$line" in "default via $1 dev $iface "*|'') ;; *) echo "$line" ;; esac
    done <<EOF
$listing
EOF
}

read_stock_rules() {
    local listing line
    listing=$(ip -4 rule show) || return 1
    while IFS= read -r line; do
        case "$line" in "$fallback_pref:"*|"$modem_pref:"*|'') ;; *) echo "$line" ;; esac
    done <<EOF
$listing
EOF
}

main_default_iface() {
    local name dest gateway flags refs use metric rest best= min=0
    while read -r name dest gateway flags refs use metric rest; do
        [ "$dest" = 00000000 ] || continue
        if [ -z "$best" ] || [ "$metric" -lt "$min" ]; then
            best=$name
            min=$metric
        fi
    done < /proc/net/route
    echo "$best"
}

manager_uid() {
    local name uid rest
    while read -r name uid rest; do
        [ "$name" = com.nemesis.manager ] || continue
        case "$uid" in ''|*[!0-9]*) return 1 ;; esac
        [ "$uid" -ge 10000 ] || return 1
        break
    done < /data/system/packages.list
    [ "$name" = com.nemesis.manager ] || return 1
    local owner=$uid
    while read -r name uid rest; do
        if [ "$uid" = "$owner" ] && [ "$name" != com.nemesis.manager ]; then return 1; fi
    done < /data/system/packages.list
    echo "$owner"
}

read_modem_sources() {
    local path device listing family address rest
    for path in /sys/class/net/*; do
        device=${path##*/}
        case "$device" in rmnet*|ccmni*|pdp*|ppp*|wwan*|qmi*|cdma*|uwbr*) ;; *) continue ;; esac
        listing=$(ip -4 addr show dev "$device") || return 1
        while read -r family address rest; do
            [ "$family" = inet ] && echo "${address%/*}"
        done <<EOF
$listing
EOF
    done
    return 0
}

copy_stock_routes() (
    set -f
    # Install connected routes before defaults with gateways.
    while IFS= read -r line; do
        case "$line" in default*|'') ;; *) ip -4 route append table "$fallback_table" $line || exit 1 ;; esac
    done < "$state/stock-main"
    while IFS= read -r line; do
        case "$line" in default*) ip -4 route append table "$fallback_table" $line || exit 1 ;; esac
    done < "$state/stock-main"
    # Preserve an unreachable destination when the original main table had no route.
    ip -4 route add unreachable default metric 2147483647 table "$fallback_table"
)

install_guard() {
    local tool=$1 table=$2 marker=$3 uid=$4 modem
    firewall "$tool" -t "$table" -S "$modem_chain" >/dev/null 2>&1
    [ "$?" = 1 ] || return 1
    echo "$uid" > "$marker" && firewall "$tool" -t "$table" -N "$modem_chain" || return 1
    for modem in $modem_patterns; do
        firewall "$tool" -t "$table" -A "$modem_chain" -o "$modem" -m owner --uid-owner "$uid" -j DROP || return 1
    done
    firewall "$tool" -t "$table" -I OUTPUT 1 -j "$modem_chain"
}

check_guard() {
    local tool=$1 table=$2 uid=$3 modem
    firewall "$tool" -t "$table" -C OUTPUT -j "$modem_chain" >/dev/null 2>&1 || return 1
    for modem in $modem_patterns; do
        firewall "$tool" -t "$table" -C "$modem_chain" -o "$modem" -m owner --uid-owner "$uid" -j DROP \
            >/dev/null 2>&1 || return 1
    done
}

remove_guard() {
    local tool=$1 table=$2 marker=$3 listing
    [ -f "$marker" ] || return 0
    firewall "$tool" -t "$table" -D OUTPUT -j "$modem_chain" >/dev/null 2>&1
    firewall "$tool" -t "$table" -F "$modem_chain" >/dev/null 2>&1
    firewall "$tool" -t "$table" -X "$modem_chain" >/dev/null 2>&1
    listing=$(firewall "$tool" -t "$table" -S) || return 1
    case "$listing" in *"$modem_chain"*) return 1 ;; esac
    rm -f "$marker"
}

unpublish_default() {
    [ -f "$state/publication" ] || return 0
    local address gateway listing current failed=0 modem_ip table
    read -r address gateway < "$state/publication" || return 1
    # Keep the modem guard and the original path until Manager can no longer
    # see our advertised default, including if the TAP vanished first.
    ip -4 route del default via "$gateway" dev "$iface" src "$address" metric 0 table main >/dev/null 2>&1
    listing=$(ip -4 route show table main) || return 1
    case "$listing" in *"default via $gateway dev $iface "*) return 1 ;; esac
    rm -f "$state/published"
    ip -4 rule del pref "$fallback_pref" lookup "$fallback_table" >/dev/null 2>&1
    if [ -f "$state/modem-sources" ]; then
        while read -r modem_ip; do
            ip -4 rule del pref "$modem_pref" from "$modem_ip/32" lookup "$fallback_table" >/dev/null 2>&1
        done < "$state/modem-sources"
    fi
    ip -4 route flush table "$fallback_table" >/dev/null 2>&1
    listing=$(ip -4 rule show) || return 1
    case "$listing" in *"lookup $fallback_table"*) return 1 ;; esac
    current=$(read_table "$fallback_table") || return 1
    [ -z "$current" ] || return 1
    for table in mangle filter; do
        remove_guard iptables "$table" "$state/guard4-$table" || failed=1
        remove_guard ip6tables "$table" "$state/guard6-$table" || failed=1
    done
    [ "$failed" = 0 ] || return 1
    forget_publication
    say 'Withdrew the Store default route and restored the original routing policy'
}

verify_publication() {
    local address=$1 gateway=$2 listing uid modem_ip selected table
    [ "$(main_default_iface)" = "$iface" ] || return 1
    listing=$(read_stock_main "$gateway") || return 1
    [ "$listing" = "$(cat "$state/stock-main")" ] || return 1
    listing=$(read_stock_rules) || return 1
    [ "$listing" = "$(cat "$state/stock-rules")" ] || return 1
    listing=$(read_table "$fallback_table") || return 1
    [ "$listing" = "$(cat "$state/fallback-routes")" ] || return 1
    listing=$(read_modem_sources) || return 1
    [ "$listing" = "$(cat "$state/modem-sources")" ] || return 1
    listing=$(ip -4 rule show) || return 1
    case "$listing" in *"$fallback_pref:"*"lookup $fallback_table"*) ;; *) return 1 ;; esac
    while read -r modem_ip; do
        case "$listing" in
            *"$modem_pref:"*"from $modem_ip lookup $fallback_table"*|\
            *"$modem_pref:"*"from $modem_ip/32 lookup $fallback_table"*) ;;
            *) return 1 ;;
        esac
    done < "$state/modem-sources"
    uid=$(manager_uid) || return 1
    for table in mangle filter; do
        [ "$uid" = "$(cat "$state/guard4-$table")" ] &&
            check_guard iptables "$table" "$uid" || return 1
        if [ -e /proc/net/if_inet6 ]; then
            [ "$uid" = "$(cat "$state/guard6-$table")" ] &&
                check_guard ip6tables "$table" "$uid" || return 1
        fi
    done
    live "$address" "$gateway" || return 1
    selected=$(ip -4 route get 8.8.8.8) || return 1
    case " $selected " in *" dev $iface "*) return 0 ;; *) return 1 ;; esac
}

publish_default() {
    local address=$1 gateway=$2 listing rules routes line dest uid modem_ip table
    [ -f "$state/dns" ] && [ ! -f "$state/publication" ] || return 1
    live "$address" "$gateway" || return 1
    rules=$(ip -4 rule show) || return 1
    case "$rules" in *"lookup $fallback_table"*|*"$fallback_pref:"*|*"$modem_pref:"*) return 1 ;; esac
    listing=$(read_table "$fallback_table") || return 1
    [ -z "$listing" ] || return 1
    listing=$(read_table default) || return 1
    [ -z "$listing" ] || return 1
    routes=$(ip -4 route show table main) || return 1
    case "$routes" in *" dev $iface "*) return 1 ;; esac

    # KitKat netd can look up individual destinations in main before the
    # policy table. Require an explicit route for each such destination.
    while IFS= read -r line; do
        case "$line" in
            *"lookup main"*)
                set -- $line
                if [ "$#" = 5 ] && [ "$1" = 32766: ] && [ "$2 $3 $4 $5" = 'from all lookup main' ]; then
                    continue
                fi
                [ "$#" = 7 ] && [ "$2 $3 $4" = 'from all to' ] && [ "$6 $7" = 'lookup main' ] || return 1
                dest=$5
                case "$dest" in */*) ;; *) dest="$dest/32" ;; esac
                listing=$(ip -4 route show table main exact "$dest") || return 1
                [ -n "$listing" ] || return 1 ;;
        esac
    done <<EOF
$rules
EOF
    uid=$(manager_uid) || return 1
    echo "$routes" > "$state/stock-main" && echo "$rules" > "$state/stock-rules" &&
        read_modem_sources > "$state/modem-sources" &&
        echo "$address $gateway" > "$state/publication.new" &&
        mv "$state/publication.new" "$state/publication" || return 1
    copy_stock_routes &&
        ip -4 route show table "$fallback_table" > "$state/fallback-routes" &&
        ip -4 rule add pref "$fallback_pref" lookup "$fallback_table" || return 1
    while read -r modem_ip; do
        ip -4 rule add pref "$modem_pref" from "$modem_ip/32" lookup "$fallback_table" || return 1
    done < "$state/modem-sources"
    # Guard Manager both before and after any output mark changes the route.
    for table in mangle filter; do
        install_guard iptables "$table" "$state/guard4-$table" "$uid" || return 1
        if [ -e /proc/net/if_inet6 ]; then
            install_guard ip6tables "$table" "$state/guard6-$table" "$uid" || return 1
        fi
    done

    # The main table is visible to NEMESIS Manager. Prepending keeps the
    # original routes in place and the policy table still carries the traffic.
    ip -4 route prepend default via "$gateway" dev "$iface" onlink src "$address" metric 0 table main &&
        verify_publication "$address" "$gateway" && : > "$state/published" || return 1
    say "Published the NEMESIS Store default route on $iface"
}

refresh_publication() {
    local preferred backup neighbor trace= resolver
    if [ -f "$state/published" ] && verify_publication "$1" "$2"; then return 0; fi
    unpublish_default || return 1
    [ -f "$state/dns" ] || return 2
    if [ ! -f "$state/probes-checked" ]; then
        trace="$state/probe-flow"
        say "Checking the USB path from $1 via $2 at $(date '+%Y-%m-%d %H:%M:%S')"
        ip -4 route get "$dns_primary" from "$1" oif "$iface"
    fi
    # A lease and a matching kernel route do not prove that the phone can
    # reach the Internet. Check DNS over the actual USB link before making
    # Manager use it. Prefer the second resolver if the first does not answer.
    if "$base/bin/usb-tether" --check-dns "$1" "$dns_primary" ${trace:+"$trace"}; then
        preferred=$dns_primary backup=$dns_secondary
    elif "$base/bin/usb-tether" --check-dns "$1" "$dns_secondary" ${trace:+"$trace"}; then
        preferred=$dns_secondary backup=$dns_primary
    else
        : > "$state/store-dns-failed"
        say "No Store DNS answer over $iface from $dns_primary or $dns_secondary; will retry"
        neighbor=$(ip -4 neigh show to "$2" dev "$iface" 2>/dev/null)
        say "USB gateway $2 neighbor: ${neighbor:-no entry}"
        if [ -n "$trace" ]; then
            : > "$state/probes-checked"
            for resolver in "$dns_primary" "$dns_secondary"; do
                "$base/bin/usb-tether" --check-tcp "$1" "$resolver" "$trace"
            done
        fi
        filter -n -v -x -L "$input_chain"
        return 2
    fi
    : > "$state/probes-checked"
    rm -f "$state/store-dns-failed"
    ndc_ok setifdns "$iface" '' "$preferred" "$backup" || return 2
    ndc_ok flushif "$iface" >/dev/null 2>&1
    say "Store DNS answered over $iface via $preferred"
    publish_default "$1" "$2" && return 0
    unpublish_default || return 1
    say 'Store route unavailable on this routing configuration. USB app routing is active.'
    return 2
}
