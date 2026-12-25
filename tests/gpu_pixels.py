#!/usr/bin/env python3
"""gpu_pixels.py - check the virtio-gpu test's screenshot against the guest's own claims.

The DOS half of the virtio-gpu test (dos/tools/vgputest.c) draws eight colour
bars through the VBE interface and prints, for each bar, the point it expects
to be that colour:

    GPUBAR 1 150,10 255 0 0

which is a claim about the *display* that no guest-side check can make: the
pixels have left the guest.  This script reads those lines out of the COM1 log
and compares them with the QMP screendump the harness took at the end of the
run.  The 9x VxD (win9x/gpu/vgpu9x.c) prints the same lines, so the same
checker proves the same chain on both guests.  A colour bar is right only if
the host really shows what the guest drew through its banked window - which
covers the whole chain: the window copy, the shadow memory,
TRANSFER_TO_HOST_2D, RESOURCE_FLUSH and the scanout.

The screenshot is taken by QEMU's `screendump`, so its size is the display's,
i.e. the resolution the driver put on the scanout (800x600 for the test's mode
0x141) - a mismatch there is a failure of its own.

    tests/gpu_pixels.py build/gpu.png build/ci-gpu.log

The image is read by the small decoder below rather than by Pillow: the CI
image installs no Pillow, and a test that quietly skips itself when a package
is missing is not a test.  What QEMU 10 actually writes for a screendump is a
*binary PPM* (`P6`) whatever the file is called - the old version of this
script only worked because Pillow sniffs the content rather than the name - so
both that and a PNG are handled here.  (The answers were checked against
Pillow's on the same files when this was written.)
"""
import re
import struct
import sys
import zlib


def ppm_read(data):
    """(width, height, bytes): a binary PPM (P6) or PGM (P5) netpbm file."""
    fields, pos = [], 0
    while len(fields) < 4:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":                  # a comment line
            while pos < len(data) and data[pos] != 0x0A:
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(data[start:pos])
    pos += 1                                             # one whitespace byte
    magic, w, h, maxval = fields[0], int(fields[1]), int(fields[2]), int(fields[3])
    if magic not in (b"P6", b"P5") or maxval > 255:
        raise ValueError("unsupported netpbm %s (maxval %d)" % (magic, maxval))
    channels = 3 if magic == b"P6" else 1
    raw = data[pos:pos + w * h * channels]
    if len(raw) < w * h * channels:
        raise ValueError("truncated netpbm: %d of %d bytes"
                         % (len(raw), w * h * channels))
    if channels == 3:
        return w, h, bytearray(raw)
    out = bytearray(w * h * 3)
    for i in range(w * h):
        out[i * 3] = out[i * 3 + 1] = out[i * 3 + 2] = raw[i]
    return w, h, out


def image_read(path):
    """(width, height, RGB bytes) for what a screendump lands on disk."""
    data = open(path, "rb").read()
    if data[:1] == b"P":
        return ppm_read(data)
    if data[:8] == b"\x89PNG\r\n\x1a\n":
        return png_read(data)
    raise ValueError("neither a netpbm image nor a PNG (first bytes %r)"
                     % data[:8])


def png_read(data):
    """(width, height, bytes) for an 8-bit RGB/RGBA non-interlaced PNG."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG file")

    pos, w, h, bpp, idat = 8, 0, 0, 0, b""
    while pos + 8 <= len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", body)
            if depth != 8 or ctype not in (2, 6) or inter != 0:
                raise ValueError("unsupported PNG: %d bit, colour type %d, "
                                 "interlace %d" % (depth, ctype, inter))
            bpp = 3 if ctype == 2 else 4
        elif typ == b"IDAT":
            idat += body
        elif typ == b"IEND":
            break
        pos += 12 + ln
    if not w or not bpp:
        raise ValueError("no IHDR")

    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(w * h * 3)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if f:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                if f == 1:
                    line[i] = (line[i] + a) & 0xFF
                elif f == 2:
                    line[i] = (line[i] + b) & 0xFF
                elif f == 3:
                    line[i] = (line[i] + ((a + b) >> 1)) & 0xFF
                elif f == 4:
                    q = a + b - c
                    pa, pb, pc = abs(q - a), abs(q - b), abs(q - c)
                    line[i] = (line[i] + (a if pa <= pb and pa <= pc
                                          else (b if pb <= pc else c))) & 0xFF
                else:
                    raise ValueError("unknown PNG filter %d" % f)
        prev = line
        row = y * w * 3
        for x in range(w):
            s = x * bpp
            d = row + x * 3
            out[d] = line[s]
            out[d + 1] = line[s + 1]
            out[d + 2] = line[s + 2]
    return w, h, out


def main():
    if len(sys.argv) != 3:
        print("usage: gpu_pixels.py SCREENSHOT LOG")
        return 2
    png, log = sys.argv[1], sys.argv[2]

    text = open(log, "r", errors="replace").read().replace("\r", "")
    bars = re.findall(r"GPUBAR (\d+) (\d+),(\d+) (\d+) (\d+) (\d+)", text)
    if not bars:
        print("gpu_pixels: no GPUBAR lines in %s - did the guest get that far?" % log)
        return 1

    try:
        w, h, pixels = image_read(png)
    except Exception as e:   # a dump we cannot read is a failed test, not a crash
        print("gpu_pixels: %s: %s" % (png, e))
        return 1

    if len(pixels) < w * h * 3:
        print("gpu_pixels: %s: only %d of %d pixel bytes"
              % (png, len(pixels), w * h * 3))
        return 1

    def at(x, y):
        d = (y * w + x) * 3
        return (pixels[d], pixels[d + 1], pixels[d + 2])

    ok = True
    # the mode the guest says it put on the scanout.  Two guests print it, each
    # in its own voice: the DOS tool answers VBE, so it reports the mode it set
    # ("VGPUTEST: mode 0x141 set: 800x600x32"), and the 9x VxD has no VBE call
    # to answer and says "VGPU9X: mode 640x480x32 on scanout 0".  Either way
    # the host's screenshot has to be exactly that size - which is why it is
    # checked and not assumed.
    want_size = (re.search(r"VGPUTEST: mode \d+ set: (\d+)x(\d+)x(\d+)", text)
                 or re.search(r"VGPU9X: mode (\d+)x(\d+)x(\d+)", text))
    if want_size:
        gw, gh = int(want_size.group(1)), int(want_size.group(2))
        if (w, h) != (gw, gh):
            print("gpu_pixels: the screenshot is %dx%d, the guest set %dx%d"
                  % (w, h, gw, gh))
            ok = False

    for idx, x, y, r, g, b in bars:
        x, y, r, g, b = int(x), int(y), int(r), int(g), int(b)
        if x >= w or y >= h:
            print("  bar %s at (%d,%d): outside the %dx%d screenshot"
                  % (idx, x, y, w, h))
            ok = False
            continue
        got = at(x, y)
        if got == (r, g, b):
            print("  bar %s at (%d,%d): %s ok" % (idx, x, y, got))
        else:
            print("  bar %s at (%d,%d): host shows %s, the guest drew %s"
                  % (idx, x, y, got, (r, g, b)))
            ok = False

    print("gpu_pixels: %s" % ("the host shows every bar" if ok else "MISMATCH"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
