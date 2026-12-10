#!/usr/bin/env python3
"""Verify an Espressif 0xe9 firmware .bin image and export it as a C byte array .h file."""
import argparse
import os
import struct


def verify_and_describe_0xe9(data):
    """Validate 0xe9 magic, segments, 16-byte alignment, and 0xef XOR checksum."""
    if len(data) < 16 or (len(data) % 16) != 0:
        raise ValueError(f"Invalid 0xe9 size {len(data)} (must be >=16 and multiple of 16)")
    magic, seg_cnt, flash_mode, flash_sf, entry = struct.unpack_from("<BBBBI", data, 0)
    if magic != 0xE9:
        raise ValueError(f"Bad magic: 0x{magic:02x} (expected 0xe9)")

    off = 8
    segs = []
    csum = 0xEF
    for idx in range(seg_cnt):
        if off + 8 > len(data):
            raise ValueError(f"Truncated segment {idx} header at offset 0x{off:x}")
        load_addr, seg_len = struct.unpack_from("<II", data, off)
        off += 8
        if off + seg_len > len(data) - 1:
            raise ValueError(f"Segment {idx} overflows image (addr=0x{load_addr:08x}, len=0x{seg_len:x})")
        seg_bytes = data[off : off + seg_len]
        for b in seg_bytes:
            csum ^= b
        off += seg_len
        segs.append((load_addr, seg_len))

    pad_len = (len(data) - 1) - off
    if pad_len < 0 or pad_len >= 16:
        raise ValueError(f"Unexpected trailing padding {pad_len} bytes after segments")
    if any(b != 0 for b in data[off : len(data) - 1]):
        raise ValueError("Non-zero padding byte before checksum")
    actual_csum = data[-1]
    if actual_csum != csum:
        raise ValueError(f"Checksum mismatch: got 0x{actual_csum:02x}, expected 0x{csum:02x}")

    return {
        "seg_cnt": seg_cnt,
        "flash_mode": flash_mode,
        "flash_sf": flash_sf,
        "entry": entry,
        "segs": segs,
        "size": len(data),
        "checksum": actual_csum,
    }


def write_c_header(data, out_h, array_name):
    """Write C byte array header matching Espressif eagle_fw*.h layout."""
    lines = [
        "/*",
        " * Rebuilt bare-metal ESP8266/ESP8089 firmware array",
        " * Generated from verified 0xe9 binary image",
        " */",
        "",
        f"static u8 {array_name}[] =",
        "{",
    ]
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        hex_str = ", ".join(f"0x{b:02x}" for b in chunk)
        comma = "," if i + 16 < len(data) else ""
        lines.append(f"\t {hex_str}{comma}")
    lines.append("};")
    lines.append("")
    with open(out_h, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


def main():
    ap = argparse.ArgumentParser(description="Verify 0xe9 firmware .bin and convert to C .h byte array")
    ap.add_argument("in_bin", help="Input 0xe9 firmware binary")
    ap.add_argument("out_h", help="Output C header file")
    ap.add_argument("--name", default=None, help="C array symbol name (default: stem of out_h)")
    args = ap.parse_args()

    with open(args.in_bin, "rb") as f:
        data = f.read()

    info = verify_and_describe_0xe9(data)
    arr_name = args.name or os.path.splitext(os.path.basename(args.out_h))[0]
    write_c_header(data, args.out_h, arr_name)

    seg_desc = ", ".join(f"0x{a:08x}:0x{l:x}" for a, l in info["segs"])
    print(
        f"[0xe9 OK] {os.path.basename(args.in_bin)} ({info['size']} B): "
        f"entry=0x{info['entry']:08x}, segs={info['seg_cnt']} [{seg_desc}], "
        f"csum=0x{info['checksum']:02x} -> {args.out_h} ({arr_name}[])"
    )


if __name__ == "__main__":
    main()
