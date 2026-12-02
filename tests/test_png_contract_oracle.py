#!/usr/bin/env python3
"""
test_png_contract_oracle.py - independent format oracle for the PNG write
contract suite.

This is a SECOND, language-independent judge for the artifacts dumped by
test_png_write_contract.c into a directory containing manifest.tsv.  It uses
only the Python standard library:

  * struct/zlib  - chunk framing, CRC-32 and the battle-tested zlib inflate
                   (which also verifies the Adler-32 trailer);
  * its own RFC 2083 scanline unfilter (all five filter types);
  * a re-implementation of the deterministic original-pixel patterns from
    test_png_write_contract.c, including the agreed vertical orientation.

It never imports project code and must be run with `python3 -I` (isolated
mode).  Exit status is 0 iff every manifest artifact is a spec-valid PNG
whose reconstructed pixels equal the original pixels the C suite fed the
writer.
"""

import os
import struct
import sys
import zlib

PNG_SIG = b"\x89PNG\r\n\x1a\n"
F_TEMPLATE = (
    ".****.",
    ".*....",
    ".***..",
    ".*....",
    ".*....",
)
FLAT_CHANNEL = (11, 22, 33, 44)
COLOR_TYPE_FOR_COMP = {1: 0, 2: 4, 3: 2, 4: 6}


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def unfilter(raw, width, height, bpp):
    """Reconstruct tightly packed 8-bit pixels from filtered scanlines."""
    row_bytes = width * bpp
    out = bytearray(width * height * bpp)
    pos = 0
    for y in range(height):
        ftype = raw[pos]
        pos += 1
        dst_start = y * row_bytes
        prev_start = (y - 1) * row_bytes if y > 0 else None
        for i in range(row_bytes):
            x = raw[pos]
            pos += 1
            left = out[dst_start + i - bpp] if i >= bpp else 0
            up = out[prev_start + i] if prev_start is not None else 0
            up_left = (
                out[prev_start + i - bpp]
                if prev_start is not None and i >= bpp
                else 0
            )
            if ftype == 0:
                val = x
            elif ftype == 1:
                val = (x + left) & 0xFF
            elif ftype == 2:
                val = (x + up) & 0xFF
            elif ftype == 3:
                val = (x + ((left + up) >> 1)) & 0xFF
            elif ftype == 4:
                val = (x + paeth(left, up, up_left)) & 0xFF
            else:
                raise ValueError("illegal PNG filter type %d on row %d"
                                 % (ftype, y))
            out[dst_start + i] = val
    if pos != len(raw):
        raise ValueError("filtered stream has %d unconsumed bytes"
                         % (len(raw) - pos))
    return bytes(out)


def pattern_value(kind, w, h, x, y, c, seed):
    if kind == 0:  # PAT_COORD
        return (x * 37 + y * 91 + c * 53 + 17) & 0xFF
    if kind == 2:  # PAT_FLAT
        return FLAT_CHANNEL[c & 3]
    if kind == 3:  # PAT_NOISE (mirrors the C hash with 32-bit wrapping)
        hv = ((x * 2654435761) & 0xFFFFFFFF) ^ ((y * 2246822519) & 0xFFFFFFFF)
        hv ^= (c * 3266489917) & 0xFFFFFFFF
        hv ^= seed & 0xFFFFFFFF
        hv = (hv ^ ((hv << 13) & 0xFFFFFFFF)) & 0xFFFFFFFF
        hv ^= hv >> 17
        hv = (hv ^ ((hv << 5) & 0xFFFFFFFF)) & 0xFFFFFFFF
        return hv & 0xFF
    if kind == 1:  # PAT_F6X5
        on = F_TEMPLATE[y][x] == "*"
        if c == 0:
            return 255 if on else 0
        if c == 1:
            return 0
        return 0 if on else 255
    raise ValueError("unknown pattern kind %d" % kind)


def expected_pixels(row):
    """row = manifest fields; return the exact PNG-top-down expected raster."""
    name, w, h, comp, kind, pad, flip, level, seed, ff = row
    w, h, comp, kind = int(w), int(h), int(comp), int(kind)
    flip = int(flip)
    seed = int(seed)
    out = bytearray(w * h * comp)
    for r in range(h):
        src_y = h - 1 - r if flip else r
        for x in range(w):
            for c in range(comp):
                out[(r * w + x) * comp + c] = pattern_value(
                    kind, w, h, x, src_y, c, seed)
    return bytes(out)


def parse_png(path):
    """Strict chunk walk with CRC verification; returns (ihdr, idat)."""
    data = open(path, "rb").read()
    if data[:8] != PNG_SIG:
        raise ValueError("bad signature")
    off = 8
    chunks = []
    idat = bytearray()
    ihdr = None
    while off < len(data):
        if len(data) - off < 12:
            raise ValueError("truncated chunk header at %d" % off)
        length = struct.unpack(">I", data[off:off + 4])[0]
        ctype = data[off + 4:off + 8]
        body = data[off + 8:off + 8 + length]
        crc_stored = struct.unpack(">I",
                                   data[off + 8 + length:off + 12 + length])[0]
        crc_calc = zlib.crc32(ctype + body) & 0xFFFFFFFF
        if crc_stored != crc_calc:
            raise ValueError("CRC mismatch in chunk %r" % ctype)
        chunks.append(ctype.decode("ascii"))
        if ctype == b"IHDR":
            if length != 13:
                raise ValueError("IHDR length %d" % length)
            ihdr = struct.unpack(">IIBBBBB", body)
        elif ctype == b"IDAT":
            idat += body
        elif ctype == b"IEND":
            if length != 0 or off + 12 + length != len(data):
                raise ValueError("bad IEND / trailing bytes")
            break
        off += 12 + length
    else:
        raise ValueError("missing IEND")
    if chunks != ["IHDR", "IDAT", "IEND"]:
        raise ValueError("unexpected chunk sequence: %r" % chunks)
    if ihdr is None:
        raise ValueError("missing IHDR")
    return ihdr, bytes(idat), data


def check_artifact(dump_dir, row):
    name = row[0]
    path = os.path.join(dump_dir, name + ".png")
    w, h, comp = int(row[1]), int(row[2]), int(row[3])
    ihdr, idat, _raw_file = parse_png(path)
    iw, ih, depth, ctype, cmeth, fmeth, interlace = ihdr
    problems = []
    if (iw, ih) != (w, h):
        problems.append("IHDR dims %dx%d != manifest %dx%d" % (iw, ih, w, h))
    if depth != 8:
        problems.append("bit depth %d != 8" % depth)
    if ctype != COLOR_TYPE_FOR_COMP[comp]:
        problems.append("color type %d != expected %d for comp %d"
                        % (ctype, COLOR_TYPE_FOR_COMP[comp], comp))
    if (cmeth, fmeth, interlace) != (0, 0, 0):
        problems.append("methods/interlace = (%d,%d,%d)"
                        % (cmeth, fmeth, interlace))
    # zlib wrapper constraints (RFC 1950)
    cmf, flg = idat[0], idat[1]
    if (cmf & 0x0F) != 8 or (cmf >> 4) > 7:
        problems.append("bad zlib CMF %02x" % cmf)
    if (cmf * 256 + flg) % 31 != 0 or (flg & 0x20):
        problems.append("bad zlib FLG %02x" % flg)
    # zlib.decompress verifies the Adler-32 trailer itself.
    try:
        filtered = zlib.decompress(idat)
    except zlib.error as exc:
        return ["zlib inflate failed: %s" % exc]
    want_filtered_len = h * (1 + w * comp)
    if len(filtered) != want_filtered_len:
        problems.append("filtered length %d != %d"
                        % (len(filtered), want_filtered_len))
        return problems
    try:
        recon = unfilter(filtered, w, h, comp)
    except ValueError as exc:
        return ["unfilter failed: %s" % exc]
    want = expected_pixels(row)
    if recon != want:
        first = next((i for i in range(len(want)) if recon[i] != want[i]), 0)
        problems.append("pixel mismatch at byte %d: got %02x want %02x "
                        "(name=%s)" % (first, recon[first], want[first], name))
    return problems


def main(argv):
    if len(argv) != 2:
        print("usage: test_png_contract_oracle.py <dump-dir>")
        return 2
    dump_dir = argv[1]
    manifest = os.path.join(dump_dir, "manifest.tsv")
    if not os.path.isfile(manifest):
        print("manifest not found: %s" % manifest)
        return 2
    total = 0
    failed = 0
    with open(manifest, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip("\n")
            if not line:
                continue
            row = line.split("\t")
            total += 1
            problems = check_artifact(dump_dir, row)
            if problems:
                failed += 1
                print("ORACLE FAIL %s" % row[0])
                for p in problems:
                    print("    - %s" % p)
            else:
                print("oracle ok   %s" % row[0])
    print("\nPython/zlib oracle: %d artifacts checked, %d failed"
          % (total, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
