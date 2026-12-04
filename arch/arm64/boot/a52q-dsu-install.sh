#!/bin/sh
# Installs the Darwin system image into the a52q's userdata as the DSU image the loader finds (spec 001, M0).
# THIS ERASES ANDROID'S USERDATA (decision D3: all of it). The loader must be up (xnuloader in fastboot).
#
#   a52q-dsu-install.sh IMAGE [CHUNK_MB]
#     IMAGE     the system image (APFS, from mkapfs.py); its size must be a multiple of 512 bytes
#     CHUNK_MB  the size of each download, in MB (default 64; at most the loader's max-download-size)
#
# It writes two things: the lp_metadata block into the metadata partition (tools/dsu/make_lp.py), and the image
# into userdata from its start, in chunks, each read back by the loader. Then "fastboot oem dsu" must report the
# image as found. Nothing is written until the loader has its install commands (oem install meta | data | end).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
IMAGE="$1"; CHUNK_MB="${2:-64}"
[ -f "$IMAGE" ] || { echo "usage: $0 IMAGE [CHUNK_MB]" >&2; exit 2; }
SIZE=$(stat -f %z "$IMAGE" 2>/dev/null || stat -c %s "$IMAGE")
[ $((SIZE % 512)) -eq 0 ] || { echo "the image size is not a multiple of 512 bytes" >&2; exit 2; }
fastboot devices | grep -q xnuloader || { echo "the loader is not up (fastboot shows no xnuloader)" >&2; exit 1; }
WORK=$(mktemp -d -t a52q-dsu-install)
trap 'rm -rf "$WORK"' EXIT
python3 "$TOP/tools/dsu/make_lp.py" "$SIZE" "$WORK/lp.bin"
CHUNK=$((CHUNK_MB * 1024 * 1024))
MAX=$(fastboot getvar max-download-size 2>&1 | sed -n 's/^max-download-size: *//p' | tail -1)
if [ -n "$MAX" ]; then
	M=$((MAX))
	[ "$CHUNK" -le "$M" ] || { echo "chunk ${CHUNK_MB} MB is more than the loader takes (max-download-size $MAX)" >&2; exit 2; }
fi
echo "installing $SIZE bytes into userdata (ERASES ANDROID), in $CHUNK_MB MB chunks"
fastboot oem install meta
fastboot stage "$WORK/lp.bin"
fastboot oem install data "$(printf '%x' "$SIZE")"
N=$(( (SIZE + CHUNK - 1) / CHUNK ))
i=0
while [ "$i" -lt "$N" ]; do
	# each chunk is cut from the image as it is sent (no second copy of the 4 GB on the disk)
	dd if="$IMAGE" of="$WORK/part" bs="$CHUNK" skip="$i" count=1 2>/dev/null
	fastboot stage "$WORK/part"
	rm -f "$WORK/part"
	i=$((i + 1))
done
fastboot oem install end
fastboot oem dsu
echo "done: 'fastboot oem dsu' above must say the image is found; then a52q-dsu-boot.sh"
