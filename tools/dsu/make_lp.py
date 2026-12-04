#!/usr/bin/env python3
"""Build the lp_metadata block that tells the loader where the DSU image lies in userdata.

usage: make_lp.py IMAGE_SIZE_BYTES OUT.bin [--start-sector N]

The block is 4096 bytes of geometry (magic at 0), then a metadata header at 4096, then one partition
named "system_gsi" with one linear extent covering the image. The layout is the one dsu_extents.c reads
(LP_GEOMETRY_MAGIC, LP_HEADER_MAGIC, header_size 128, the partition table at 0, the extent table after it).
The loader does not verify the checksums Android's liblp writes, so none are written here.
"""
import struct
import sys

GEOMETRY_MAGIC = 0x616C4467   # "gDla" little-endian, as dsu_extents.c reads it
HEADER_MAGIC = 0x414C5030     # "0PLA"
HEADER_SIZE = 128
PART_ENTRY = 52
EXTENT_ENTRY = 24
GEOMETRY_SIZE = 4096
LINEAR = 0


def build(image_bytes, start_sector=0):
    if image_bytes <= 0 or image_bytes % 512:
        raise SystemExit("image size must be a positive multiple of 512 bytes")
    count = image_bytes // 512

    geometry = struct.pack('<I', GEOMETRY_MAGIC).ljust(GEOMETRY_SIZE, b'\0')

    # partition table: name (36), attributes (4), first extent (4), number of extents (4), group index (4)
    name = b'system_gsi'.ljust(36, b'\0')
    part = name + struct.pack('<IIII', 0, 0, 1, 0)
    assert len(part) == PART_ENTRY

    # extent: number of sectors (8), target type (4, linear = 0), target data = start sector (8), target device (4)
    ext = struct.pack('<Q', count) + struct.pack('<I', LINEAR) + struct.pack('<Q', start_sector) + struct.pack('<I', 0)
    assert len(ext) == EXTENT_ENTRY

    tables = part + ext
    tables_size = len(tables)

    header = bytearray(HEADER_SIZE)
    struct.pack_into('<I', header, 0, HEADER_MAGIC)
    struct.pack_into('<I', header, 8, HEADER_SIZE)               # header_size
    struct.pack_into('<I', header, 44, tables_size)              # tables_size
    struct.pack_into('<I', header, 80, 0)                        # partitions offset (relative to the tables)
    struct.pack_into('<I', header, 84, 1)                        # partitions
    struct.pack_into('<I', header, 88, PART_ENTRY)               # partition entry size
    struct.pack_into('<I', header, 92, PART_ENTRY)               # extents offset (after the partitions)
    struct.pack_into('<I', header, 96, 1)                        # extents
    struct.pack_into('<I', header, 100, EXTENT_ENTRY)            # extent entry size

    block = geometry + bytes(header) + tables
    # whole 4 KB blocks: the loader writes the metadata block as blocks (install_write)
    return block.ljust((len(block) + 4095) // 4096 * 4096, b'\0')


def main(argv):
    start = 0
    args = list(argv[1:])
    if '--start-sector' in args:
        i = args.index('--start-sector')
        start = int(args[i + 1], 0)
        del args[i:i + 2]
    if len(args) != 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    block = build(int(args[0], 0), start)
    with open(args[1], 'wb') as f:
        f.write(block)
    print("wrote %d bytes: system_gsi, %d sectors from sector %d" % (len(block), int(args[0], 0) // 512, start))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
