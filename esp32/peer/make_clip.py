#!/usr/bin/env python3
"""make_clip.py - Step 36: put an .h264 clip into the board's "clip" flash partition.

    python3 make_clip.py clip.h264 clip.bin       # the image: a 16-byte header + the stream
    python3 -m esptool -p <port> -b 2000000 write_flash 0x410000 clip.bin

The partition is raw flash: nothing says where a file ends (unwritten flash
reads as ff ff ff ...). So the image starts with a header:

    8 bytes  "WRCLIP01"
    4 bytes  length of the stream, little endian
    4 bytes  CRC-32 of the stream (the board checks it: a half-written
             or stale partition must not be played)

0x410000 is where partitions.csv puts "clip" (after the 4 MB app at 0x10000);
`idf.py partition-table` prints the table if that ever changes.
"""
import struct
import sys
import zlib

if len(sys.argv) != 3:
    sys.exit(__doc__)
data = open(sys.argv[1], "rb").read()
if not data.startswith(b"\x00\x00\x00\x01") and not data.startswith(b"\x00\x00\x01"):
    sys.exit("not an Annex B .h264 stream (no start code at the beginning)")
if len(data) + 16 > 6 * 1024 * 1024:
    sys.exit("too big for the 6 MB partition")
open(sys.argv[2], "wb").write(b"WRCLIP01" + struct.pack("<II", len(data), zlib.crc32(data)) + data)
print(f"{sys.argv[2]}: {len(data)} bytes of video + 16-byte header")
