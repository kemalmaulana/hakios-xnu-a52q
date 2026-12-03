#!/bin/sh
# Prints the running kernel's new log lines every few seconds, each line once. Run it while a boot is up
# (the loader answers fastboot and the kernel runs); Ctrl-C stops it.
#
#   tools/livelog.sh [SECONDS]     SECONDS between polls (default 3, a positive whole number)
#
# Each poll runs `fastboot oem log` (the loader stages the kernel's log) and `fastboot get_staged` (fetches it).
# The snapshot is kept with its footer line and empty lines dropped, and binary lines dropped. The lines not
# printed before are found by the position of the previous snapshot's last line in the new one (searched from
# the end, so a log that grew, or lost old lines from the start of its ring, still lines up). If that line is not
# in the new snapshot, a "gap" line is printed and the whole snapshot follows.
# If the loader does not answer, one line says so and polling goes on until it does.
set -eu

usage() {
	echo "usage: $0 [SECONDS]" >&2
	exit 2
}

[ $# -le 1 ] || usage
secs=${1:-3}
case $secs in
''|*[!0-9]*|0) usage ;;
esac

raw=$(mktemp)
prev=$(mktemp)
new=$(mktemp)
trap 'rm -f "$raw" "$prev" "$new"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Writes the snapshot in $1 to $2 without the footer, empty lines and binary lines.
clean() {
	LC_ALL=C grep -a -v -x -F -e '== END OF LOG ==' -e '' "$1" | LC_ALL=C grep -a -v '[^[:print:][:blank:]]' > "$2"
}

# Prints the lines of $new that are not in $prev.
show() {
	last=$(tail -n 1 "$prev")
	if [ -z "$last" ]; then
		cat "$new"
		return 0
	fi
	n=$(LC_ALL=C grep -a -n -F -x -- "$last" "$new" | tail -n 1 | cut -d: -f1)
	if [ -z "$n" ]; then
		echo "livelog: ... gap: the last line shown before is not in this snapshot (the ring dropped it, or the log restarted); the whole snapshot follows"
		cat "$new"
	else
		tail -n +"$((n + 1))" "$new"
	fi
}

down=0
while :; do
	if fastboot oem log >/dev/null 2>&1 && fastboot get_staged "$raw" >/dev/null 2>&1; then
		down=0
		clean "$raw" "$new" || :
		show
		cp "$new" "$prev"
	elif [ "$down" -eq 0 ]; then
		echo "livelog: the loader did not answer (no kernel running, or the phone is not at the loader)"
		down=1
	fi
	sleep "$secs"
done
