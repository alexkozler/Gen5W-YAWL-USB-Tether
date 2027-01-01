# SPDX-License-Identifier: AGPL-3.0-only
# Part of network.sh: the Store route. NEMESIS Manager only loads when the main table's first default route is not the
# built-in modem's. So the phone's default is shown there, and a copy of the original routes is asked before that table:
# everything else keeps its way. The approach is YAWL AA Tunnel's.
fallback_table=202 fallback_pref=32765
modem_pref=17708  # What has the modem's own address keeps the original routes too.
guard=NTETH_MGR
modem_names='rmnet+ ccmni+ pdp+ ppp+ wwan+ qmi+ cdma+ uwbr+'
tools=iptables
[ ! -e /proc/net/if_inet6 ] || tools='iptables ip6tables'

first_default() { # The interface that Manager sees.
    local name dest gateway flags refs use metric rest best= min=0
    while read -r name dest gateway flags refs use metric rest; do
        [ "$dest" = 00000000 ] || continue
        [ -n "$best" ] && [ "$metric" -ge "$min" ] || { best=$name min=$metric; }
    done < /proc/net/route
    echo "$best"
}

manager_uid() {
    local name uid rest
    while read -r name uid rest; do
        [ "$name" = com.nemesis.manager ] || continue
        [ "$uid" -ge 10000 ] && echo "$uid"
        return
    done < /data/system/packages.list
    return 1
}

# netd can send single destinations to the main table before anything else. Each needs a route of its own there, or it
# would go to the phone now.
main_is_safe() { # rules, routes
    local IFS="$nl" line to
    for line in $1; do
        case "$line" in
            32766:*'from all lookup main'*) ;;
            *'from all to '*'lookup main'*)
                to=${line#*from all to }
                case "$nl$2" in *"$nl${to%% *} "*) ;; *) return 1 ;; esac ;;
            *'lookup main'*) return 1 ;;
        esac
    done
}

modem_rules() { # rules: "from <address>" for each
    local IFS="$nl" line
    for line in $(having "$modem_pref:" "$(having "lookup $fallback_table" "$1")"); do
        line=${line#*from }
        echo "from ${line%% *}"
    done
}

# While Manager sees the phone it must not use the modem. POSTROUTING is where a packet's last way out is known.
guard_manager() { # tool, uid
    local rules name
    rules=$(firewall "$1" -t mangle -S) || return 1
    case "$rules" in *"--uid-owner $2 -j $guard"*)
        case "$rules" in *"-A $guard -o ${modem_names##* } -j DROP"*) return 0 ;; esac ;;
    esac
    remove_guard "$1" "$rules"
    firewall "$1" -t mangle -N "$guard" || return 1
    for name in $modem_names; do firewall "$1" -t mangle -A "$guard" -o "$name" -j DROP || return 1; done
    firewall "$1" -t mangle -I POSTROUTING 1 -m owner --uid-owner "$2" -j "$guard"
}

remove_guard() { # tool, rules
    case "$2" in *"$guard"*) ;; *) return 0 ;; esac
    delete_rules "$1" mangle "$(having "-j $guard" "$2")"
    firewall "$1" -t mangle -F "$guard" && firewall "$1" -t mangle -X "$guard"
}

publish() { # address, gateway, rules, "from <address>" of the modem, whether another connection goes first
    local uid main have first= tool
    uid=$(manager_uid) || { say 'Store route: NEMESIS Manager is not installed'; return 1; }
    main=$(table main) && have=$(table "$fallback_table") || return 1
    main=$(without " dev $iface" "$main")
    main_is_safe "$3" "$main" || { say 'Store route: not possible with the routing rules here'; return 1; }
    if [ ! -f "$state/store" ]; then
        [ -z "$have$(table default)" ] || { say "Store route: table $fallback_table is in use"; return 1; }
        ! uses "$3" "$fallback_table" || { say "Store route: another package uses table $fallback_table"; return 1; }
        : > "$state/store" || return 1
        # What the original routes do not reach must not go on to the main table.
        first="route add unreachable default metric 2147483647 table $fallback_table
rule add pref $fallback_pref lookup $fallback_table"
    fi

    have=$(without unreachable "$have")
    remove "$(missing "$have" "$main" 'route del ' " table $fallback_table")
$(missing "$(modem_rules "$3")" "$4" "rule del pref $modem_pref " " lookup $fallback_table")"
    # The connected routes first: a gateway has to be reachable.
    change "$(missing "$(without default "$main")" "$have" 'route append ' " table $fallback_table")
$(missing "$(having default "$main")" "$have" 'route append ' " table $fallback_table")
$first
$(missing "$4" "$(modem_rules "$3")" "rule add pref $modem_pref " " lookup $fallback_table")" || return 1
    for tool in $tools; do guard_manager "$tool" "$uid" || return 1; done

    # The other one may want to be first here too. If both insisted, each would answer the other's change for ever.
    [ -z "$5" ] && [ "$(first_default)" != "$iface" ] || return 0
    remove "route del default dev $iface table main"
    change "route prepend default via $2 dev $iface onlink src $1 metric 0 table main"
}

unpublish() {
    local rules tool
    [ -f "$state/store" ] || return 0
    # Manager stops seeing the phone before the rest goes.
    remove "route del default dev $iface table main"
    [ "$(first_default)" != "$iface" ] && rules=$(ip -4 rule show) || return 1
    remove "$(missing "$(modem_rules "$rules")" '' "rule del pref $modem_pref " " lookup $fallback_table")
rule del pref $fallback_pref lookup $fallback_table
route flush table $fallback_table"
    for tool in $tools; do
        rules=$(firewall "$tool" -t mangle -S) && remove_guard "$tool" "$rules" || return 1
    done
    rules=$(ip -4 rule show) && ! uses "$rules" "$fallback_table" || return 1
    rm -f "$state/store"
}
