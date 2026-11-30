#!/usr/bin/env python3
# packet durations of an Opus packet file (">HI" length, index, payload; e.g. AMR_TEST_RX of sip_amr_test.py),
# from the TOC byte (RFC 6716 3.1); usage: opus_toc.py <file>
import collections, struct, sys

d = open(sys.argv[1], "rb").read(); o = 0; durs = collections.Counter(); modes = collections.Counter()
while o + 6 <= len(d):
    n, _ = struct.unpack(">HI", d[o:o + 6]); p = d[o + 6:o + 6 + n]; o += 6 + n
    if not p:
        continue
    c, code = p[0] >> 3, p[0] & 3
    size = [10, 20, 40, 60][c % 4] if c < 12 else [10, 20][c % 2] if c < 16 else [2.5, 5, 10, 20][c % 4]
    frames = 1 if code == 0 else 2 if code in (1, 2) else (p[1] & 0x3f if len(p) > 1 else 0)
    durs[size * frames] += 1
    modes["SILK" if c < 12 else "hybrid" if c < 16 else "CELT"] += 1
print("packet durations (ms):", dict(sorted(durs.items())), "modes:", dict(modes))
