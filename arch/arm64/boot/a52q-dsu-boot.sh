#!/bin/sh
# Boots HakiOS on the a52q from the system image already in userdata (the Android DSU image), with no
# 4 GB upload: the fast loop of M0 (Documentation/specs/001-dsu-fastloop.md). The loader must be up
# (xnuloader in fastboot), and the image must already be installed in userdata.
#
#   a52q-dsu-boot.sh KERNEL RAMDISK SIZE_HEX [EXTRA_BOOT_ARGS]
#     KERNEL     the built kernel (BUILD/obj/mach.development.bcm2837)
#     RAMDISK    the small image with the init, sent as usual (it is small)
#     SIZE_HEX   the byte size of the installed system image in hex (what "oem dsu" reports)
#     EXTRA_BOOT_ARGS  optional, appended to the boot arguments (e.g. "aks_trace=1")
#
# The loader reads the first SIZE_HEX bytes of the installed image into its resident area ("oem dsu load"),
# which is what "oem ramdisk" would have got over USB, and then starts the kernel with the same boot arguments
# as a52q-usb-boot.sh. "oem dsu patch" (not used here) writes into the image in place.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL="$1"; RAMDISK="$2"; SIZE="$3"; EXTRA="$4"
[ -f "$KERNEL" ] && [ -f "$RAMDISK" ] && [ -n "$SIZE" ] || { echo "usage: $0 KERNEL RAMDISK SIZE_HEX [EXTRA_BOOT_ARGS]" >&2; exit 2; }
PAYLOAD="$(mktemp -t a52q-dsu-payload).bin"
python3 "$HERE/mkpayload.py" --usb --rdres "$SIZE" -o "$PAYLOAD" loader.efi="$HERE/loader.efi" kernel="$KERNEL" \
    ramdisk="$RAMDISK" --cmdline "bootcpu=7 vtimer=1 timer_intid=19 rtc=1 $EXTRA"
fastboot devices | grep -q xnuloader || { echo "the loader is not up (fastboot shows no xnuloader)" >&2; exit 1; }
fastboot stage "$PAYLOAD"
fastboot oem ramdisk
fastboot oem dsu load "$SIZE"
fastboot oem run
rm -f "$PAYLOAD"
echo "started from userdata: stop with 'fastboot oem stop', read the log with 'fastboot get_staged FILE'"
