#!/system/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Sends the head unit's public IPv4 traffic to the phone, and gives everything back.
#
#   network.sh <package> sync <address> <gateway> <Store route: 1|0> [check]
#   network.sh <package> down
#
# sync compares what is there with what should be and writes only the difference, so it can run after any change of the
# head unit's networks. "check" asks the phone's internet again. It ends with
#   0  done
#   1  failed: "down" has to follow
#   2  the phone passes on no internet: the car has its own connection
# or with the sum of
#   4  another connection goes before the phone
#   8  the Store route is not possible here
#  16  other packages have chosen some users' DNS
export PATH=/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
base=$1 action=$2
shift 2
state=$base/runtime
usb=$base/bin/usb-tether
iface=usbtether0
source_table=200 source_pref=17709  # What has the phone's address. The internet check too.
public_table=201 public_pref=17710  # All public traffic, once the check has passed.
# Our rules are known by their table: others may use the same numbers, and are asked first then.
nl='
'
set -f

say() {
    local uptime idle
    read -r uptime idle < /proc/uptime
    echo "[$uptime] $*"
}

# --- Lists of lines

having() { # text, lines
    local IFS="$nl" line
    for line in $2; do case "$line" in *"$1"*) echo "$line" ;; esac; done
}

without() { # text, lines
    local IFS="$nl" line
    for line in $2; do case "$line" in *"$1"*) ;; *) echo "$line" ;; esac; done
}

missing() { # lines, list, before, after: each line that is not in the list, as a command
    local IFS="$nl" line
    for line in $1; do
        case "$nl$2$nl" in *"$nl$line$nl"*) ;; *) echo "$3$line$4" ;; esac
    done
}

# --- Routes and rules

table() {
    local IFS="$nl" line out
    if ! out=$(ip -4 route show table "$1" 2>&1); then
        # KitKat's word for a table that was never used.
        case "$out" in *'does not exist'*) return 0 ;; *) say "Table $1: $out" >&2; return 1 ;; esac
    fi
    for line in $out; do echo "${line% }"; done
}

change() { # one ip command per line. KitKat's ip has no -batch.
    local IFS="$nl" line
    for line in $1; do IFS=' '; ip -4 $line || return 1; done
}

remove() { # the same for what may have gone already, with the interface for example
    local IFS="$nl" line
    for line in $1; do IFS=' '; ip -4 $line >/dev/null 2>&1; done
}

uses() { # rules, table
    case "$1 " in *"lookup $2"[!0-9]*) ;; *) return 1 ;; esac
}

leads() { # "from <address>", or nothing: whether the internet is reached over the phone
    route=$(ip -4 route get 1.1.1.1 "$@" 2>&1)
    route=${route%%"$nl"*}
    case "$route " in *" dev $iface "*) ;; *) return 1 ;; esac
}

# --- Firewall

# A write fails when netd or another package writes at the same moment. Then it is not in, and is done again.
firewall() {
    local try=1 out status
    while :; do
        out=$("$@" 2>&1)
        status=$?
        case "$status:$out" in 4:*|*'Try again'*|*'temporarily unavailable'*) ;; *) break ;; esac
        [ "$try" -lt 6 ] || break
        try=$((try + 1))
    done
    [ -z "$out" ] || echo "$out"
    return "$status"
}

delete_rules() { # tool, table, rules as listed
    local IFS="$nl" rule
    for rule in $3; do IFS=' '; firewall "$1" -t "$2" -D ${rule#-A }; done
}

# The factory's INPUT rules can drop what arrives on an interface they do not know. Only answers are let in.
open_input() {
    local rules
    rules=$(firewall iptables -S INPUT) || return 1
    rules=$(having " -i $iface " "$rules")
    case "$rules" in *"ESTABLISHED -j ACCEPT$nl"*'-j DROP') return 0 ;; esac
    delete_rules iptables filter "$rules"
    firewall iptables -I INPUT 1 -i "$iface" -j DROP &&
        firewall iptables -I INPUT 1 -i "$iface" -m state --state ESTABLISHED,RELATED -j ACCEPT
}

# --- DNS

resolver() { # Success is only in the text of the answer.
    answer=$(ndc resolver "$@" 2>&1)
    case "$answer" in 200\ *) return 0 ;; *) return 1 ;; esac
}

# Android keeps one choice for each user, and refuses a range in which another package has made one. Then each half is
# asked for, until only those users are left out. runtime/dns has what was given, as the command that ends it wants it.
claim() { # first user, last user
    local middle
    if resolver setifaceforuidrange "$iface" "$1" "$2"; then
        echo "$form$1 $2" >> "$state/dns"
    elif [ "$1" != "$2" ]; then
        middle=$((($1 + $2) / 2))
        claim "$1" "$middle" && claim $((middle + 1)) "$2"
    else
        others="$others$1 " count=$((count + 1))
        [ "$count" -le 50 ]  # More than that is a package that has chosen for everybody.
    fi
}

claim_users() { # users, or ranges of them as first-last
    local range form count=0
    # KitKat came with two forms of the command that ends this. An unused UID range shows which one is here.
    resolver clearifaceforuidrange "$iface" 2147483646 2147483646
    case "$answer" in *'Wrong number of arguments'*) form= ;; *) form="$iface " ;; esac
    others=
    for range in $1; do
        claim "${range%-*}" "${range#*-}" || { say "DNS: $answer"; return 1; }
    done
    [ -z "$others" ] || [ "$others" = "$1 " ] || say "DNS: other packages have chosen for the users $others"
    echo "$others" > "$state/others"
}

give_dns_back() {
    local range
    [ -f "$state/dns" ] || return 0
    while read -r range; do
        resolver clearifaceforuidrange $range
        case "$answer" in
            200\ *|*'Invalid argument'*|*'No such file'*) ;;  # The last two: there is none.
            *) say "DNS: $answer"; return 1 ;;
        esac
    done < "$state/dns"
    resolver flushif "$iface"
    rm -f "$state/dns" "$state/others"
}

# --- Steps

. "$base/scripts/publish.sh" || exit 1

# The phone's address with routes of its own. Nothing else uses them yet.
prepare() { # address, gateway
    local rules route boot
    rules=$(ip -4 rule show) || return 1
    if uses "$rules" "$source_table" || uses "$rules" "$public_table"; then
        say "Another package uses routing tables $source_table and $public_table"; return 1
    fi
    [ -z "$(table "$source_table")$(table "$public_table")" ] || {
        say "Routing tables $source_table and $public_table are in use"; return 1; }
    route=$(ip -4 route get "$1" 2>/dev/null)
    case "$route" in local\ *) say "The head unit has the address $1 already"; return 1 ;; esac

    read -r boot < /proc/sys/kernel/random/boot_id
    echo "$boot $1" > "$state/active" || return 1
    change "addr add $1/32 dev $iface
route add $2/32 dev $iface scope link src $1 table $source_table
route add default via $2 dev $iface onlink src $1 table $source_table
rule add pref $source_pref from $1/32 lookup $source_table"
}

# Public traffic and DNS go to the phone. What the head unit passes on for others (iif is not lo) does not.
take_over() { # address, gateway, networks to leave out, resolvers
    resolver setifdns "$iface" '' $4 || { say "DNS: $answer"; return 1; }
    : > "$state/dns" && claim_users 0-19999 || return 1
    resolver flushif "$iface"
    change "route add default via $2 dev $iface onlink src $1 table $public_table
$(missing "$3" '' 'route replace ' " table $public_table")
rule add pref $public_pref iif lo lookup $public_table" || return 1
    leads || { say "The internet is not reached over the phone: $route"; return 1; }
}

# The car has its own connection again. The phone's address stays, for the next check.
give_back() { # rules
    local failed=0
    unpublish || failed=1  # The apps' DNS does not wait for that.
    if uses "$1" "$public_table"; then remove "rule del pref $public_pref lookup $public_table
route flush table $public_table"; fi
    give_dns_back && return "$failed"
}

sync() { # address, gateway, Store route, check
    local rules networks leave_out have resolvers route others= carried=1 behind= result=0
    [ -f "$state/active" ] || prepare "$1" "$2" || return 1
    rules=$(ip -4 rule show) && networks=$("$usb" --networks) && open_input || return 1
    uses "$rules" "$source_table" || { say 'The routing rule has gone'; return 1; }
    uses "$rules" "$public_table" || carried=
    leave_out=$(having 'throw ' "$networks")

    # What is set up already stays so behind another connection. Otherwise all is left to that one until it goes.
    if ! leads from "$1"; then
        case "$(table "$source_table")" in *default*) ;; *) say 'The route to the phone has gone'; return 1 ;; esac
        say "Another connection goes first: $route"
        [ -n "$carried" ] || return 4
        behind=1 result=4
    elif [ -n "$4" ] || [ -z "$carried" ]; then
        resolvers=$("$usb" --check "$1") || { give_back "$rules" && return 2; return 1; }
    fi
    if [ -n "$carried" ]; then
        have=$(table "$public_table") || return 1
        case "$have" in *"default via $2 dev $iface"*) ;; *) say 'The route to the phone has gone'; return 1 ;; esac
        change "$(missing "$leave_out" "$have" 'route replace ' " table $public_table")" || return 1
        remove "$(missing "$(having 'throw ' "$have")" "$leave_out" 'route del ' " table $public_table")"
        read -r others < "$state/others"
        [ -z "$others" ] || claim_users "$others" || return 1
    else
        take_over "$1" "$2" "$leave_out" "$resolvers" && rules=$(ip -4 rule show) || return 1
    fi
    [ -z "$others" ] || result=$((result + 16))

    if [ "$3" = 1 ]; then
        [ -z "$behind" ] || [ -f "$state/store" ] || return "$result"
        publish "$1" "$2" "$rules" "$(having 'from ' "$networks")" "$behind" && return "$result"
        result=$((result + 8))
    fi
    unpublish && return "$result"
    return 1
}

down() {
    local rules boot active address
    [ -f "$state/active" ] || return 0
    read -r boot < /proc/sys/kernel/random/boot_id
    read -r active address < "$state/active"
    if [ "$active" != "$boot" ]; then  # The restart has taken everything down.
        rm -f "$state/active" "$state/dns" "$state/others" "$state/store"
        return 0
    fi
    rules=$(ip -4 rule show) && give_back "$rules" || return 1
    remove "rule del pref $source_pref lookup $source_table
route flush table $source_table
route flush table $public_table
addr del $address/32 dev $iface"
    rules=$(firewall iptables -S INPUT) || return 1
    delete_rules iptables filter "$(having " -i $iface " "$rules")"

    rules=$(ip -4 rule show)$nl$(firewall iptables -S INPUT) || return 1
    if uses "$rules" "$source_table" || uses "$rules" "$public_table" || [ -n "$(having " -i $iface " "$rules")" ]; then
        say 'Something is left'; return 1
    fi
    rm -f "$state/active"
}

case "$action" in
    sync) sync "$@" ;;
    down) down || down || down ;;  # Nobody may be there to ask again.
    *) exit 1 ;;
esac
