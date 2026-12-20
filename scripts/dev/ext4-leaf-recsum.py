#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Recompute the metadata_csum tail of one ext4 directory leaf block.

Used by verify-ext4-fault.sh to plant a defect in a directory block whose
checksum must still hold, so the block is judged on its contents and not
refused for the checksum: ext4-leaf-recsum.py <image> <block> <dir-inode>.
crc32c as ext4 uses it - seeded with ~0, no final inversion - over the
volume's uuid (or s_checksum_seed), the inode number and generation, then
the block up to its twelve-byte tail.
"""
import struct
import sys


def crc32c(crc, data):
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc


def main():
    img, blk, ino = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    with open(img, 'r+b') as f:
        f.seek(1024)
        sb = f.read(1024)
        bs = 1024 << struct.unpack_from('<I', sb, 0x18)[0]
        ipg = struct.unpack_from('<I', sb, 0x28)[0]
        isz = struct.unpack_from('<H', sb, 0x58)[0]
        incompat = struct.unpack_from('<I', sb, 0x60)[0]
        if struct.unpack_from('<I', sb, 0x64)[0] & 0x400 == 0:
            sys.exit('no metadata_csum')
        seed = (struct.unpack_from('<I', sb, 0x270)[0] if incompat & 0x2000
                else crc32c(0xFFFFFFFF, sb[0x68:0x78]))
        # the inode's generation, from its table
        gdt = (1 if bs == 1024 else 0) + 1
        dsz = struct.unpack_from('<H', sb, 0xFE)[0] if incompat & 0x80 else 32
        g, idx = (ino - 1) // ipg, (ino - 1) % ipg
        f.seek(gdt * bs + g * dsz)
        d = f.read(dsz)
        table = struct.unpack_from('<I', d, 8)[0]
        if dsz >= 64:
            table |= struct.unpack_from('<I', d, 0x28)[0] << 32
        f.seek(table * bs + idx * isz)
        gen = struct.unpack_from('<I', f.read(isz), 0x64)[0]
        c = crc32c(crc32c(seed, struct.pack('<I', ino)), struct.pack('<I', gen))
        f.seek(blk * bs)
        block = f.read(bs)
        c = crc32c(c, block[:bs - 12])
        f.seek(blk * bs + bs - 4)
        f.write(struct.pack('<I', c))


if __name__ == '__main__':
    main()
