#!/usr/bin/env python3
"""Generate a PS4 gdd system daemon param.sfo for PSCordia Daemon (PSCD00002)."""

import struct
import sys
from pathlib import Path

FMT_UTF8 = 0x0204
FMT_UINT32 = 0x0404


def make_param_sfo(out_path: Path) -> None:
    entries = [
        ("ATTRIBUTE", FMT_UINT32, 4, 4, struct.pack("<I", 0)),
        ("CATEGORY", FMT_UTF8, 4, 4, b"gdd\x00"),
        ("CONTENT_ID", FMT_UTF8, 1, 48, b"\x00" + b"\x00" * 47),
        ("FORMAT", FMT_UTF8, 4, 4, b"ngh\x00"),
        ("TITLE", FMT_UTF8, 18, 128, b"Music Core Server\x00".ljust(128, b"\x00")),
        ("TITLE_ID", FMT_UTF8, 10, 12, b"NPXS21007\x00".ljust(12, b"\x00")),
        ("VERSION", FMT_UTF8, 6, 8, b"01.00\x00".ljust(8, b"\x00")),
    ]

    key_table = bytearray()
    val_table = bytearray()
    index_entries = []

    for key, fmt, vlen, vmax, vbytes in entries:
        key_offset = len(key_table)
        val_offset = len(val_table)
        key_table.extend(key.encode("ascii") + b"\x00")
        assert len(vbytes) == vmax
        val_table.extend(vbytes)
        index_entries.append((key_offset, fmt, vlen, vmax, val_offset))

    header_size = 20
    index_size = len(index_entries) * 16
    key_table_offset = header_size + index_size
    while (key_table_offset + len(key_table)) % 4 != 0:
        key_table.append(0)
    data_table_offset = key_table_offset + len(key_table)

    out = bytearray()
    out.extend(struct.pack("<4sIIII", b"\x00PSF", 0x00000101, key_table_offset, data_table_offset, len(index_entries)))
    for key_offset, fmt, vlen, vmax, val_offset in index_entries:
        out.extend(struct.pack("<HHIII", key_offset, fmt, vlen, vmax, val_offset))
    out.extend(key_table)
    out.extend(val_table)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out)


if __name__ == "__main__":
    target = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("PSCD00002_param.sfo")
    make_param_sfo(target)
