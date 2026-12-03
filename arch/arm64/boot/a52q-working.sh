#!/bin/sh
# Packs the A52 (a52q) boot image that is known to boot to the console shell (launchd stub).
# Usage: a52q-working.sh KERNEL_MACH RAMDISK UEFI_PACK OUT_IMG
# Settings: the kernel runs on core 7 (bootcpu=7, the loader watches that core); the virtual timer
# (vtimer=1, INTID 19) is the one the GIC delivers on this phone; the RTC driver is on (rtc=1);
# the haptic driver stays off (haptic=1 stalls the boot). The loader adds rd=md0 for the ramdisk.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL="$1"; RAMDISK="$2"; UEFI="$3"; OUT="$4"
PAYLOAD="$(mktemp)"
python3 "$HERE/mkpayload.py" -o "$PAYLOAD" loader.efi="$HERE/loader.efi" kernel="$KERNEL" ramdisk="$RAMDISK" \
    --cmdline "bootcpu=7 vtimer=1 timer_intid=19 rtc=1"
python3 "$HERE/mkboot.py" --board a52q --uefi "$UEFI" -p "$PAYLOAD" -o "$OUT"
rm -f "$PAYLOAD"
