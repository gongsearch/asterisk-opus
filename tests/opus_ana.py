#!/usr/bin/env python3
# compare the recordings of opus_live.sh (rec-<label>-<case>.bin, G.722 at the callee); needs numpy, ffmpeg
#   opus_ana.py <dir> <label>...                     cases clean, loss10, loss25 (drop every 10th/4th) and dtx
#   opus_ana.py <dir> --cmp <label> <ref-case> <case> <drop> <burst>
#                                                    <case> against the lossless <ref-case>; <burst> packets
#                                                    lost in a row every <drop> packets (AMR_TEST_BURST)
# For each loss case: length, and the SNR against the lossless run (aligned), overall and in the 20 ms slots
# of the lost packets (0 dB = as bad as silence).
import struct, subprocess, sys
import numpy as np

RATE = 16000
F = RATE // 50


def pcm(d, label, case):
    b = open("%s/rec-%s-%s.bin" % (d, label, case), "rb").read(); o = 0; out = []
    while o + 6 <= len(b):
        n, _ = struct.unpack(">HI", b[o:o + 6]); out.append(b[o + 6:o + 6 + n]); o += 6 + n
    r = subprocess.run(["ffmpeg", "-loglevel", "error", "-f", "g722", "-i", "-", "-f", "s16le", "-"],
                       input=b"".join(out), capture_output=True).stdout
    return np.frombuffer(r, np.int16).astype(float)


def align(x, ref):
    n = min(len(ref), len(x), 4 * RATE)
    c = np.correlate(x[:n], ref[:n // 2], "full")[n // 2 - 1:]
    return int(np.argmax(c[: n // 2]))


def snr(ref, x):
    e = np.sum((ref - x) ** 2)
    return 10 * np.log10(np.sum(ref ** 2) / e) if e > 0 else 99.0


def compare(ref, x, drop, burst):
    line = "%.2f s (%+5.0f ms)" % (len(x) / RATE, (len(x) - len(ref)) * 1000 / RATE)
    if abs(len(x) - len(ref)) > 3 * F:
        return line + ", shorter: lost packets were not filled"
    if len(x) >= len(ref):
        off = align(x, ref); y, r = x[off:], ref
    else:  # shorter: something at the start is missing -> shift the reference instead
        off = align(ref, x); y, r = x, ref[off:]
    n = min(len(y), len(r)); y, r = y[:n], r[:n]
    lost = np.zeros(n, bool)
    for k in range(n // F):
        if 3 <= k % drop < 3 + burst:
            lost[k * F:(k + 1) * F] = True
    # the lost slots shift with the start of the recording; take the best phase of the pattern
    best = max(snr(r[np.roll(lost, sh * F)], y[np.roll(lost, sh * F)]) for sh in range(-3, 4))
    # per second, aligned locally (a gap that was not filled shifts everything after it)
    seg = []
    for k in range(0, len(x) - RATE, RATE):
        blk = x[k:k + RATE]; lo = max(0, k - 8 * F); w = ref[lo:k + RATE + 8 * F]
        c = np.correlate(w, blk, "valid"); o = int(np.argmax(c))
        seg.append((snr(w[o:o + RATE], blk), lsd(w[o:o + RATE], blk)))
    return line + ", SNR %.1f dB, in the lost slots %.1f dB; per second (aligned): SNR median %.1f dB, LSD median %.2f dB" % (
        snr(r, y), best, float(np.median([a for a, _ in seg])), float(np.median([b for _, b in seg])))


def lsd(a, b):
    """log-spectral distance (dB) over 20 ms frames with speech; phase-blind, fits vocoder-style recovery"""
    d = []
    for k in range(0, len(a) - F, F):
        A = np.abs(np.fft.rfft(a[k:k + F] * np.hanning(F))) + 1e-3
        B = np.abs(np.fft.rfft(b[k:k + F] * np.hanning(F))) + 1e-3
        if np.mean(a[k:k + F] ** 2) > 1e4:
            d.append(np.sqrt(np.mean((20 * np.log10(A / B)) ** 2)))
    return float(np.mean(d)) if d else 0.0


D = sys.argv[1]
if sys.argv[2] == "--cmp":
    label, rc, case, drop, burst = sys.argv[3], sys.argv[4], sys.argv[5], int(sys.argv[6]), int(sys.argv[7])
    print("%s %-8s %s" % (label, case, compare(pcm(D, label, rc), pcm(D, label, case), drop, burst)))
    sys.exit(0)
for label in sys.argv[2:]:
    ref = pcm(D, label, "clean")
    print("== %s: lossless %.2f s" % (label, len(ref) / RATE))
    for case, drop in (("loss10", 10), ("loss25", 4)):
        print("   %-6s %s" % (case, compare(ref, pcm(D, label, case), drop, 1)))
    x = pcm(D, label, "dtx")
    print("   dtx    %.2f s of 20.00 s" % (len(x) / RATE))
