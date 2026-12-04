#!/bin/sh
# Boots HakiOS on the a52q over USB: the loader must already be up (flash the USB-mode boot image first,
# with heimdall in download mode; the loader then shows as "xnuloader" to fastboot).
#
#   a52q-usb-boot.sh KERNEL RAMDISK SYSTEM_IMAGE
#     KERNEL        the built kernel (BUILD/obj/mach.development.bcm2837)
#     RAMDISK       the small image with the init (/sbin/init, /etc/rc, /etc/var.skel)
#     SYSTEM_IMAGE  the Darwin system image (its size goes to the loader as rdres)
#
# It sends a payload that names the system image as the resident root, sends the image, and starts the kernel.
# The kernel then runs until the host stops it (fastboot oem stop); the log comes back with fastboot get_staged.
# The boot arguments are the ones the milestone was reached with: bootcpu=7 (the loader watches that core),
# vtimer=1 timer_intid=19 (the virtual timer the GIC delivers here), rtc=1. No touch argument (touch is parked).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL="$1"; RAMDISK="$2"; SYSTEM="$3"
[ -f "$KERNEL" ] && [ -f "$RAMDISK" ] && [ -f "$SYSTEM" ] || { echo "usage: $0 KERNEL RAMDISK SYSTEM_IMAGE" >&2; exit 2; }
RDRES=$(python3 -c "import os,sys;print('%x' % os.path.getsize(sys.argv[1]))" "$SYSTEM")
PAYLOAD="$(mktemp -t a52q-payload).bin"
python3 "$HERE/mkpayload.py" --usb --rdres "$RDRES" -o "$PAYLOAD" loader.efi="$HERE/loader.efi" kernel="$KERNEL" \
    ramdisk="$RAMDISK" --cmdline "bootcpu=7 vtimer=1 timer_intid=19 rtc=1"
fastboot devices | grep -q xnuloader || { echo "the loader is not up (fastboot shows no xnuloader)" >&2; exit 1; }
fastboot stage "$PAYLOAD"
fastboot oem ramdisk
fastboot stage "$SYSTEM"
fastboot oem run
rm -f "$PAYLOAD"
echo "started: stop with 'fastboot oem stop', read the log with 'fastboot get_staged FILE'"
