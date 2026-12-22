#!/bin/sh
# webproxy.sh on|off|show: the bench's web relay (hil relay) as macOS's proxy, and back. Run as root on the Pi.
#
# The cable to the bench has no router, and macOS uses no proxy on a network without one: it calls itself offline. So `on`
# also names the bench's address as the router, with the address the Pi has already. Nothing is routed there (ip_forward is
# 0 on the PiKVM, and the kernel's guard refuses every packet that leaves the cable): only the relay answers, on one port,
# for the names of its list. `off` puts DHCP back and the proxies off.
H=192.168.77.1
P=8118
say() { echo "webproxy: $*"; }

# the service of the interface that has an address on the cable
dev=$(route -n get $H 2> /dev/null | awk '/interface:/ {print $2}')
svc=$(networksetup -listnetworkserviceorder | awk -v d="Device: $dev)" '
	/^\([0-9*]+\)/ { sub(/^\([0-9*]+\) /, ""); name = $0 }
	index($0, d) { print name; exit }')
[ -n "$svc" ] || { say "no network service on the cable (interface '$dev')"; exit 1; }

case $1 in
on)
	ip=$(ipconfig getifaddr "$dev")
	case $ip in 192.168.77.*) ;; *) say "$dev has '$ip', not an address of the cable"; exit 1 ;; esac
	networksetup -setmanual "$svc" "$ip" 255.255.255.0 $H
	networksetup -setwebproxy "$svc" $H $P off
	networksetup -setsecurewebproxy "$svc" $H $P off
	networksetup -setproxybypassdomains "$svc" 127.0.0.1 localhost '*.local' 192.168.77.0/24
	;;
off)
	networksetup -setwebproxystate "$svc" off
	networksetup -setsecurewebproxystate "$svc" off
	networksetup -setdhcp "$svc"
	;;
show) ;;
*) echo "usage: $0 on|off|show" >&2; exit 2 ;;
esac
sleep 2
say "$svc ($dev): $(ipconfig getifaddr "$dev"), router $(networksetup -getinfo "$svc" | awk '/^Router:/ {print $2}')"
scutil --proxy | awk '/HTTPEnable|HTTPSEnable|HTTPProxy|HTTPSProxy|HTTPPort|HTTPSPort/ {printf "%s %s  ", $1, $3} END {print ""}'
