#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build a minimal TrueType font with controlled boundary glyphs.

Pure-stdlib (struct/zlib) generator so every coordinate below is auditable.
Output: diag_synth.ttf in the current directory.

Glyph set (index : meaning):
  0 .notdef            simple rectangle
  1 empty              zero-length loca entry (no outline, non-zero advance)
  2 empty_zero_contour glyf header numberOfContours=0 (space-like)
  3 negbox             outline entirely at negative x (left of origin)
  4 overbox            outline extends beyond head bbox and beyond upem
  5 hairline           stem ~6 funits wide at upem=1000 (sub-pixel at small ppem)

cmap maps U+0041('A')->3 negbox, U+0042('B')->4 overbox,
U+0043('C')->5 hairline, U+0044('D')->1 empty-loca,
U+0045('E')->2 zero-contour.
"""
import struct, sys, os

UPEM = 1000

def u16(v): return struct.pack(">H", v & 0xFFFF)
def s16(v): return struct.pack(">h", v)
def u32(v): return struct.pack(">L", v & 0xFFFFFFFF)
def tag(s): return s.encode("ascii")

def checksum(data):
    pad = (4 - len(data) % 4) % 4
    d = data + b"\x00" * pad
    s = 0
    for i in range(0, len(d), 4):
        s = (s + struct.unpack(">L", d[i:i+4])[0]) & 0xFFFFFFFF
    return s

def simple_glyph(num_contours, bbox, contours, advance=600, lsb=0):
    """contours: list of lists of (x,y,on_curve_flag) tuples."""
    # endPtsOfContours: cumulative point index of each contour's last point
    end_pts_vals = []
    cum = 0
    for c in contours:
        cum += len(c)
        end_pts_vals.append(cum - 1)
    end_pts = b"".join(u16(i) for i in end_pts_vals)
    # no hinting instructions
    out = s16(num_contours) + struct.pack(">hhhh", *bbox) + end_pts + u16(0)
    flags = []
    xs = []
    ys = []
    for c in contours:
        for (x, y, on) in c:
            flags.append(1 if on else 0)
            xs.append(x)
            ys.append(y)
    # flags: bit0 on-curve. No repeat, no short coords -> all long deltas.
    flag_bytes = b"".join(u16(f)[1:2] for f in flags)  # low byte
    # x deltas and y deltas (all 2-byte signed)
    xd = b""
    prev = 0
    for x in xs:
        xd += s16(x - prev); prev = x
    yd = b""
    prev = 0
    for y in ys:
        yd += s16(y - prev); prev = y
    return out + flag_bytes + xd + yd, advance, lsb

def rect_glyph(x0, y0, x1, y1, advance=600):
    pts = [(x0, y0, 1), (x1, y0, 1), (x1, y1, 1), (x0, y1, 1)]
    return simple_glyph(1, (x0, y0, x1, y1), [pts], advance=advance, lsb=x0)

def main(out_path):
    # ---- glyf bodies ----
    glyphs = []  # (bytes or None, advance, lsb)
    g0, adv0, lsb0 = rect_glyph(80, 0, 520, 700, advance=600)          # .notdef
    glyphs.append((g0, adv0, lsb0))
    glyphs.append((None, 500, 0))                                      # 1 empty loca
    # 2 explicit zero-contour glyph
    g2 = s16(0) + struct.pack(">hhhh", 0, 0, 0, 0)
    glyphs.append((g2, 500, 0))
    # 3 negative-coordinate box: x from -250..-50 (entirely left of origin)
    g3, a3, l3 = rect_glyph(-250, 0, -50, 400, advance=400)
    glyphs.append((g3, a3, l3))
    # 4 overbox: extends beyond head bbox and beyond upem (up to 1250, min -350)
    g4, a4, l4 = rect_glyph(-350, -150, 1250, 1100, advance=900)
    glyphs.append((g4, a4, l4))
    # 5 hairline stem: width 6 funits (0.6% of em), height 700
    g5, a5, l5 = rect_glyph(100, 0, 106, 700, advance=300)
    glyphs.append((g5, a5, l5))

    nglyph = len(glyphs)

    # ---- build glyf + loca (long format, indexToLocFormat=1) ----
    glyf = b""
    offsets = []
    for body, _, _ in glyphs:
        offsets.append(len(glyf))
        if body is None:
            continue  # zero-length: loca repeats previous offset
        glyf += body
        pad = (4 - len(glyf) % 4) % 4
        glyf += b"\x00" * pad
    offsets.append(len(glyf))
    loca = b"".join(u32(o) for o in offsets)

    # ---- head (v1.0, 54 bytes) ----
    head = b""
    head += u32(0x00010000)          # version
    head += u32(0x00005000)          # fontRevision 0.5
    head += u32(0)                   # checksumAdjustment placeholder
    head += u32(0x5F0F3CF5)          # magicNumber
    head += u16(0x000B)              # flags
    head += u16(UPEM)               # unitsPerEm
    head += b"\x00" * 16            # created/modified LONGDATETIME dates (8 bytes each)
    head += struct.pack(">hhhh", 0, -200, 1000, 800)  # xMin,yMin,xMax,yMax (conservative)
    head += u16(0)                  # macStyle
    head += u16(8)                  # lowestRecPPEM
    head += s16(2)                  # fontDirectionHint
    head += s16(1)                  # indexToLocFormat = long
    head += s16(0)                  # glyphDataFormat
    assert len(head) == 54

    # ---- maxp v1.0, 32 bytes ----
    maxp = u32(0x00010000) + u16(nglyph) + b"\x00" * 26

    # ---- hhea v1.0, 36 bytes ----
    hhea = b""
    hhea += u32(0x00010000)
    hhea += s16(800) + s16(-200)    # ascender, descender
    hhea += s16(0)                  # lineGap
    hhea += u16(1000)               # advanceWidthMax
    hhea += s16(-350)              # minLeftSideBearing
    hhea += s16(0)                  # minRightSideBearing
    hhea += s16(1)                  # xMaxExtent
    hhea += s16(1) + s16(0)         # caretSlopeRise/Run
    hhea += s16(0) * 5             # reserved
    hhea += s16(0)                  # metricDataFormat
    hhea += u16(nglyph)             # numberOfHMetrics
    assert len(hhea) == 36

    # ---- hmtx ----
    hmtx = b"".join(u16(a) + s16(l) for (_, a, l) in glyphs)

    # ---- cmap: format 4, platform 3 / encoding 1 ----
    # segments: (start,end,delta,rangeOffset); sentinel (0,0,0,0)
    segs = [(0x41, 0x43, 3 - 0x41, 0),   # A->3 B->4 C->5 via delta
            (0x44, 0x45, 1 - 0x44, 0)]   # D->1 E->2 via delta (1-0x44=-67)
    seg_count = len(segs) + 1
    search_range = 2 * (2 ** (seg_count.bit_length() - 1))
    entry_selector = (search_range // 2).bit_length() - 1
    range_shift = 2 * seg_count - search_range
    seg_x2 = seg_count * 2
    sub = b""
    sub += u16(4)                      # format
    length_pos = len(sub)
    sub += u16(0)                      # length placeholder
    sub += u16(0)                      # language
    sub += u16(seg_x2)
    sub += u16(search_range) + u16(entry_selector) + u16(range_shift)
    for (s, e, d, r) in segs:
        sub += u16(e)
    sub += u16(0xFFFF)
    sub += u16(0)                      # reservedPad
    for (s, e, d, r) in segs:
        sub += u16(s)
    sub += u16(0xFFFF)
    for (s, e, d, r) in segs:
        sub += s16(d)
    sub += s16(1)
    for (s, e, d, r) in segs:
        sub += u16(r)
    sub += u16(0)
    sub = sub[:2] + u16(len(sub)) + sub[4:]
    cmap = u16(0) + u16(1) + u16(3) + u16(1) + u32(12) + sub

    # ---- post v3.0 (no glyph names), 32 bytes ----
    post = u32(0x00030000) + b"\x00" * 28

    tables = {
        "cmap": cmap, "glyf": glyf, "head": head, "hhea": hhea,
        "hmtx": hmtx, "loca": loca, "maxp": maxp, "post": post,
    }
    order = sorted(tables.keys())
    num = len(order)
    sf_sr = 16 * (2 ** (num.bit_length() - 1))
    sf_es = (sf_sr // 16).bit_length() - 1
    sf_rs = 16 * num - sf_sr
    header = u32(0x00010000) + u16(num) + u16(sf_sr) + u16(sf_es) + u16(sf_rs)
    offset = 12 + 16 * num
    records = b""
    bodies = b""
    body_offsets = {}
    for t in order:
        data = tables[t]
        body_offsets[t] = offset
        records += tag(t) + u32(checksum(data)) + u32(offset) + u32(len(data))
        offset += len(data)
        pad = (4 - len(data) % 4) % 4
        offset += pad
    for t in order:
        data = tables[t]
        bodies += data + b"\x00" * ((4 - len(data) % 4) % 4)
    font = header + records + bodies

    # head checksumAdjustment
    total = checksum(font)
    adj = (0xB1B0AFBA - total) & 0xFFFFFFFF
    head_off = body_offsets["head"]
    font = font[:head_off + 8] + u32(adj) + font[head_off + 12:]
    with open(out_path, "wb") as f:
        f.write(font)
    print("wrote %s (%d bytes), %d glyphs, glyf offsets=%s" %
          (out_path, len(font), nglyph, offsets))

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "diag_synth.ttf")
