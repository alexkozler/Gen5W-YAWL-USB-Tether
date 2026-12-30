#!/system/bin/sh
export PATH=/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
base=$1 action=$2
state="$base/runtime"
source_table=200
public_table=201
source_pref=17709
public_pref=17710
input_chain=NTETH_IN
iface=usbtether0
dns_primary=1.1.1.1
dns_secondary=8.8.8.8
shift 2

say() { echo "YAWL USB Tether: $*"; }

ndc_ok() {
    response=$(ndc resolver "$@" 2>&1)
    case "$response" in
        200\ *) return 0 ;;
        *) say "resolver $1: $response"; return 1 ;;
    esac
}

firewall() {
    # Retry transient contention with the factory firewall and other packages.
    local tries=0 status output
    while :; do
        output=$("$@" 2>&1)
        status=$?
        case "$status:$output" in
            4:*|*'Try again'*|*'temporarily unavailable'*)
                tries=$((tries + 1))
                [ "$tries" -lt 4 ] || break
                sleep 1 ;;
            *) break ;;
        esac
    done
    [ -z "$output" ] || echo "$output"
    return "$status"
}

filter() { firewall iptables "$@"; }

allow_replies() {
    filter "$1" "$input_chain" -d "$2/32" -m state --state ESTABLISHED,RELATED -j ACCEPT
}

. "$base/scripts/publish.sh" || exit 1

down() {
    [ -d "$state" ] || return 0
    rm -f "$state/store-dns-failed" "$state/probe-flow" "$state/probes-checked"
    local boot fail=0 address rules listing
    boot=$(cat /proc/sys/kernel/random/boot_id) || return 1
    if [ "$boot" != "$(cat "$state/boot" 2>/dev/null)" ]; then
        rm -f "$state/boot" "$state/dns" "$state/source" "$state/policy" "$state/filter" "$state/prefixes"
        forget_publication
        return 0
    fi
    unpublish_default || return 1
    if [ -f "$state/dns" ]; then
        case $(cat "$state/dns") in
            range) ndc_ok clearifaceforuidrange "$iface" 0 19999 ;;
            legacy) ndc_ok clearifaceforuidrange 0 19999 ;;
            *) return 1 ;;
        esac
        case "$response" in
            200\ *|*'Invalid argument'*|*'No such file'*)
                ndc_ok flushif "$iface" >/dev/null 2>&1
                rm -f "$state/dns" ;;
            *) fail=1 ;;
        esac
    fi
    if [ -f "$state/policy" ]; then
        address=$(cat "$state/source" 2>/dev/null)
        ip -4 rule del pref "$public_pref" lookup "$public_table" 2>/dev/null
        if [ -n "$address" ]; then
            ip -4 rule del pref "$source_pref" from "$address/32" lookup "$source_table" 2>/dev/null
        fi
        ip -4 route flush table "$public_table" 2>/dev/null
        ip -4 route flush table "$source_table" 2>/dev/null
        if [ -n "$address" ] && [ -e "/sys/class/net/$iface" ]; then
            ip -4 addr del "$address/32" dev "$iface" 2>/dev/null
        fi
        rules=$(ip -4 rule show) || return 1
        listing="$(ip -4 route show table "$source_table" 2>/dev/null)$(ip -4 route show table "$public_table" 2>/dev/null)"
        case "$rules" in
            *"$public_pref:"*|*"$source_pref:"*) fail=1 ;;
            *) if [ -z "$listing" ]; then
                   rm -f "$state/policy" "$state/source" "$state/prefixes"
               else
                   fail=1
               fi ;;
        esac
    fi
    if [ -f "$state/filter" ]; then
        filter -D INPUT -i "$iface" -j "$input_chain" >/dev/null 2>&1
        filter -F "$input_chain" >/dev/null 2>&1
        filter -X "$input_chain" >/dev/null 2>&1
        listing=$(filter -S) || return 1
        case "$listing" in *"$input_chain"*) fail=1 ;; *) rm -f "$state/filter" ;; esac
    fi
    [ "$fail" = 0 ] || say 'Cleanup incomplete. Retrying before the next connection.'
    return "$fail"
}

live() {
    local selected current
    selected=$(ip -4 route get 1.1.1.1 2>/dev/null) || return 1
    case " $selected " in *" dev $iface "*) ;; *) return 1 ;; esac
    selected=$(ip -4 route get "$2" from "$1" 2>/dev/null) || return 1
    case " $selected " in *" dev $iface "*) ;; *) return 1 ;; esac
    current=$("$base/bin/usb-tether" --prefixes) || return 1
    [ "$current" = "$(cat "$state/prefixes")" ] || return 1
    filter -C INPUT -i "$iface" -j "$input_chain" >/dev/null 2>&1 &&
        allow_replies -C "$1" >/dev/null 2>&1
}

up() {
    local address=$1 gateway=$2 bits=$3 rules routes prefixes seen= net response dns_mode selected
    shift 3
    [ "$#" -gt 0 ] || return 1
    [ -e "/sys/class/net/$iface" ] && [ ! -f "$state/policy" ] &&
        [ ! -f "$state/dns" ] && [ ! -f "$state/filter" ] || return 1
    rules=$(ip -4 rule show) || return 1
    case "$rules" in
        *"$public_pref:"*|*"$source_pref:"*|*"lookup $source_table"*|*"lookup $public_table"*)
            say 'Routing priorities or tables are already in use'; return 1 ;;
        *'lookup 197'*) say 'YAWL AA Tunnel is active. Stop its link to use USB.'; return 1 ;;
    esac
    routes="$(ip -4 route show table "$source_table" 2>/dev/null)$(ip -4 route show table "$public_table" 2>/dev/null)"
    [ -z "$routes" ] || { say 'Routing tables already contain entries'; return 1; }
    selected=$(ip -4 route get "$address" 2>/dev/null)
    case "$selected" in local\ *) say 'The DHCP client address is already assigned'; return 1 ;; esac
    prefixes=$("$base/bin/usb-tether" --prefixes) || return 1
    filter -S "$input_chain" >/dev/null 2>&1
    [ "$?" = 1 ] || { say 'Input filter name is in use or unreadable'; return 1; }

    cat /proc/sys/kernel/random/boot_id > "$state/boot" || return 1
    echo "$address" > "$state/source" || return 1
    echo "$prefixes" > "$state/prefixes" || return 1
    : > "$state/policy" || return 1
    if ! ip -4 addr add "$address/32" dev "$iface"; then return 1; fi
    ip -4 route add "$gateway/32" dev "$iface" scope link src "$address" table "$source_table" &&
        ip -4 route add default via "$gateway" dev "$iface" onlink src "$address" table "$source_table" &&
        ip -4 route add default via "$gateway" dev "$iface" onlink src "$address" table "$public_table" ||
        return 1

    # Local addresses keep their original route. DNS bound to the tether
    # address uses the separate source table, even if the phone DNS is private.
    for net in 0.0.0.0/8 10.0.0.0/8 100.64.0.0/10 127.0.0.0/8 169.254.0.0/16 \
        172.16.0.0/12 192.168.0.0/16 198.18.0.0/15 224.0.0.0/3 "$gateway/32" $prefixes; do
        case " $seen " in *" $net "*) continue ;; esac
        seen="$seen $net"
        ip -4 route add throw "$net" table "$public_table" || return 1
    done

    : > "$state/filter" || return 1
    # This chain is reached only from the package's TAP. Accept tracked replies
    # here, because the factory INPUT chains can drop traffic on unknown interfaces.
    filter -N "$input_chain" &&
        filter -A "$input_chain" -p udp --sport 67 --dport 68 -j RETURN &&
        allow_replies -A "$address" &&
        filter -A "$input_chain" -j DROP &&
        filter -I INPUT 1 -i "$iface" -j "$input_chain" || return 1
    ip -4 rule add pref "$source_pref" from "$address/32" lookup "$source_table" &&
        ip -4 rule add pref "$public_pref" lookup "$public_table" &&
        live "$address" "$gateway" || return 1

    # KitKat's DNS proxy sends from an unbound address. A private resolver
    # advertised by the phone can follow an existing vehicle route. Use the
    # same public resolvers as YAWL AA Tunnel, through the public USB policy.
    say "DHCP DNS: $*; using $dns_primary and $dns_secondary over USB"
    ndc_ok setifdns "$iface" '' "$dns_primary" "$dns_secondary" || return 1
    # KitKat shipped both clear syntaxes. Probe with an unused UID range before
    # claiming the actual mapping, so cleanup has the right form after a restart.
    ndc_ok clearifaceforuidrange "$iface" 2147483646 2147483646 >/dev/null
    case "$response" in
        *'Wrong number of arguments'*) dns_mode=legacy ;;
        *) dns_mode=range ;;
    esac
    if ! ndc_ok setifaceforuidrange "$iface" 0 19999; then return 1; fi
    if ! echo "$dns_mode" > "$state/dns"; then
        if [ "$dns_mode" = range ]; then ndc_ok clearifaceforuidrange "$iface" 0 19999
        else ndc_ok clearifaceforuidrange 0 19999; fi
        return 1
    fi
    ndc_ok flushif "$iface" >/dev/null 2>&1
    say "IPv4 active on $iface ($address/$bits via $gateway)"
}

case "$action" in
    up) up "$@" ;;
    live) live "$@" ;;
    publish) refresh_publication "$@" ;;
    unpublish) unpublish_default ;;
    down) down ;;
    *) exit 2 ;;
esac
