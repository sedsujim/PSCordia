#!/usr/bin/env python3
"""Patch PS4 param.sfo ATTRIBUTE bit 1 (0x00000002) so Cross (X) is Enter in sceImeDialogInit."""

import struct
import sys
from pathlib import Path


def patch_sfo_cross_enter(sfo_path: Path) -> None:
    data = bytearray(sfo_path.read_bytes())
    if len(data) < 20 or data[0:4] != b"\x00PSF":
        raise RuntimeError(f"Invalid PSF/SFO header in {sfo_path}")

    magic, version, key_table_off, data_table_off, count = struct.unpack_from("<4sIIII", data, 0)
    patched = False
    for i in range(count):
        entry_off = 20 + i * 16
        k_off, fmt, v_len, v_max, d_off = struct.unpack_from("<HHIII", data, entry_off)
        k_start = key_table_off + k_off
        k_end = data.index(0, k_start)
        key = data[k_start:k_end].decode("ascii", errors="ignore")
        if key == "ATTRIBUTE" and fmt == 0x0404 and v_max >= 4:
            val_pos = data_table_off + d_off
            old_val = struct.unpack_from("<I", data, val_pos)[0]
            new_val = old_val | 0x00000002  # Cross = Enter in PS4 system/IME dialogs
            struct.pack_into("<I", data, val_pos, new_val)
            print(f"[SFO] Patched {sfo_path}: ATTRIBUTE 0x{old_val:08X} -> 0x{new_val:08X}")
            patched = True
            break

    if not patched:
        raise RuntimeError(f"ATTRIBUTE uint32 entry not found in {sfo_path}")

    sfo_path.write_bytes(data)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: patch_sfo_cross_enter.py <path/to/param.sfo>")
        sys.exit(1)
    patch_sfo_cross_enter(Path(sys.argv[1]))
