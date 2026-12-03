#!/bin/sh
# Replaces one file inside the system image already installed in userdata (the Android DSU image), in place,
# with a file of the same size: the fast loop of M0 (Documentation/specs/001-dsu-fastloop.md). The loader must
# be up (xnuloader in fastboot), and the image must already be installed in userdata.
#
#   a52q-dsu-patch.sh MANIFEST IMAGE_PATH NEWFILE
#     MANIFEST    the offset manifest from tools/apfs/mkapfs.py --manifest-out
#     IMAGE_PATH  the file's path in its volume, exactly as the manifest has it
#     NEWFILE     the replacement; it must be the same size as the file in the image
#
# The manifest gives the byte offset of the file in the installed image. "oem dsu patch" makes the next
# "fastboot stage" write into the image at that offset. The file's space is rounded up to whole 4096-byte
# blocks, so NEWFILE is padded with zeros to that size. The write is read back with "oem read" and compared
# with NEWFILE.
set -e
if [ "$#" -ne 3 ] || [ ! -f "$1" ] || [ ! -f "$3" ]; then
	echo "usage: $0 MANIFEST IMAGE_PATH NEWFILE" >&2
	exit 2
fi
MANIFEST="$1"; IMAGE_PATH="$2"; NEWFILE="$3"
MATCH=$(WANT="$IMAGE_PATH" awk '{ p = substr($0, length($1) + length($2) + length($3) + 4); if (p == ENVIRON["WANT"]) { print $1, $2; exit } }' "$MANIFEST")
if [ -z "$MATCH" ]; then
	echo "not in the manifest (compressed files cannot be patched): $IMAGE_PATH" >&2
	exit 1
fi
OFFSET=${MATCH%% *}
SIZE=${MATCH#* }
N=$(stat -f %z "$NEWFILE" 2>/dev/null || stat -c %s "$NEWFILE")
A=$(( (SIZE + 4095) / 4096 * 4096 ))
if [ "$N" -gt "$A" ]; then
	echo "new file is larger than the space ($N > $A bytes)" >&2
	exit 1
fi
if [ "$N" -ne "$SIZE" ]; then
	echo "warning: the file's recorded size stays $SIZE bytes (the in-place patch cannot change it); the new file must be $SIZE bytes, it is $N" >&2
	exit 1
fi
TMP=$(mktemp -t a52q-dsu-patch)
trap 'rm -f "$TMP" "$TMP.back" "$TMP.want"' EXIT
cp "$NEWFILE" "$TMP"
if [ "$A" -gt "$N" ]; then
	dd if=/dev/zero of="$TMP" bs=1 seek="$N" count=$((A - N)) conv=notrunc 2>/dev/null
fi
fastboot devices | grep -q xnuloader || { echo "the loader is not up (fastboot shows no xnuloader)" >&2; exit 1; }
OFF_HEX=$(printf '%x' "$OFFSET")
A_HEX=$(printf '%x' "$A")
fastboot oem dsu patch "$OFF_HEX"
fastboot stage "$TMP"
VLEN=$A
if [ "$A" -gt 2097152 ]; then
	echo "note: oem read is limited to 2 MB per call; verification covers only the first 2 MB of the $A bytes" >&2
	VLEN=2097152
fi
fastboot oem read userdata "$OFF_HEX" "$(printf '%x' "$VLEN")"
fastboot get_staged "$TMP.back"
CMP_N=$N
if [ "$CMP_N" -gt "$VLEN" ]; then
	CMP_N=$VLEN
fi
head -c "$CMP_N" "$NEWFILE" > "$TMP.want"
if head -c "$CMP_N" "$TMP.back" | cmp -s - "$TMP.want"; then
	echo "patched and verified: $IMAGE_PATH ($N bytes at $OFFSET)"
else
	echo "verify failed: the bytes read back from userdata at $OFFSET do not match $NEWFILE" >&2
	exit 1
fi
