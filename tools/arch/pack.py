#!/usr/bin/env python3
"""Stream an ext4 image out of a Linux builder in Henge's HVSPARSE format."""
import errno
import os
import struct
import sys
import zlib


def pack(disk, output):
    size = os.fstat(disk).st_size
    header = struct.pack("<Q", size)
    output.write(b"HVSPARSE" + header)
    crc = zlib.crc32(header)
    pos = 0
    while pos < size:
        try:
            pos = os.lseek(disk, pos, os.SEEK_DATA)
        except OSError as error:
            if error.errno == errno.ENXIO:
                break
            raise
        end = os.lseek(disk, pos, os.SEEK_HOLE)
        while pos < end:
            count = min(8 << 20, end - pos)
            block = os.pread(disk, count, pos)
            if len(block) != count:
                raise IOError("short read from ext4 image")
            record = struct.pack("<QQ", pos, count)
            output.write(record)
            output.write(block)
            crc = zlib.crc32(block, zlib.crc32(record, crc))
            pos += count
    output.write(struct.pack("<I4sQ", crc, b"CRC1", 0))


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as source:
        pack(source.fileno(), sys.stdout.buffer)
