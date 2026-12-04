#!/bin/sh
# usbnet-mac.sh: the Mac side of the HakiOS USB network (stage 4, spec 042 section 5).
# Finds the macOS interface of the phone's CDC-ECM link (ether 02:48:4d:e5:1c:4e), sets
# 192.168.7.1/24 on it, then pings the phone at 192.168.7.2.
#
# Usage:
#   sh tools/usbnet-mac.sh        find the interface, configure it if root, ping 192.168.7.2
#   sudo sh tools/usbnet-mac.sh   same, with the address set on the interface
#   sh tools/usbnet-mac.sh log    listen for the phone's UDP log on port 5140 (stage 5)
#
# Without root the script only prints the sudo command; it never runs sudo itself.
# The address is lost at each enumeration. For a persistent address, use the networksetup
# form (find the service name with: networksetup -listallhardwareports):
#   sudo networksetup -setmanual "<service>" 192.168.7.1 255.255.255.0
set -eu

MAC=02:48:4d:e5:1c:4e
PHONE=192.168.7.2
HOST=192.168.7.1

IF=$(ifconfig -a | awk -v m="$MAC" '/^[a-z]/ { i = $1; sub(/:$/, "", i) } $1 == "ether" && tolower($2) == m { print i; exit }')
if [ -z "$IF" ]; then
	echo "no interface has ether $MAC: the phone is not enumerated yet" >&2
	exit 1
fi
echo "interface: $IF"

if [ "${1:-}" = log ]; then
	exec nc -u -l 5140
fi

if [ "$(id -u)" -eq 0 ]; then
	ifconfig "$IF" "$HOST" netmask 255.255.255.0 up
	echo "configured $IF: $HOST/24"
elif ifconfig "$IF" | grep -q "inet $HOST "; then
	echo "$IF already has $HOST/24"
else
	echo "not root; run this to set the address:"
	echo "  sudo ifconfig $IF $HOST netmask 255.255.255.0 up"
	exit 0
fi

if ping -c 5 "$PHONE"; then
	echo "ping $PHONE: answered"
else
	echo "ping $PHONE: no answer" >&2
	exit 1
fi
