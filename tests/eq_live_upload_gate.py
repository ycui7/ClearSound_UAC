#!/usr/bin/env python3
"""Live EQ kernel upload gate.

Hammers EQ:KERnel:LOAD while a 1 kHz stream is playing and checks the ADC1
loopback envelope. A torn single-buffer kernel copy shows as missing or
doubled impulse energy (RMS dips / spikes). A correct double-buffered publish
keeps every 100 ms window at the 0.5 gain of one impulse kernel.
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common.audio import bounce_rate
from common.config import load_bench_config
from common.scpi import ScpiMidi, upload_fir


def main():
    cfg = load_bench_config()
    ap = argparse.ArgumentParser()
    ap.add_argument("--dac", default=cfg["dac_alsa"])
    ap.add_argument("--midi", default=cfg["midi_dev"])
    ap.add_argument("--fs", type=int, default=48000)
    ap.add_argument("--taps", type=int, default=4096)
    ap.add_argument("--rounds", type=int, default=24)
    args = ap.parse_args()
    fs, taps = args.fs, args.taps
    amp = 0.15
    n = int(fs * 3.0)
    t = np.arange(n, dtype=np.float64) / fs
    s = np.round(amp * (1 << 31) * np.sin(2 * np.pi * 1000.0 * t)).astype(np.int32)
    st = np.column_stack([s, s]).astype(np.int32).ravel()
    tx = tempfile.NamedTemporaryFile(suffix=".raw", delete=False)
    st.tofile(tx); tx.close()
    rx_path = tx.name + ".rx"
    scpi = ScpiMidi(args.midi)
    p = None
    try:
        scpi.send("DIAG:I2S:LOOPback 1")
        scpi.send("SRC:STATe 0")
        scpi.send("EQ:STATe 0")
        scpi.send("EQ:KERnel:DEFault")
        bounce_rate(args.dac, fs)
        scpi.send("EQ:STATe 1")
        err = upload_fir(scpi, taps, 0, gain_q30=0x20000000)
        p = subprocess.Popen(
            ["aplay", "-D", args.dac, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", tx.name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        rec = subprocess.Popen(
            ["arecord", "-D", args.dac, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", "-d", "2", rx_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.25)
        for i in range(args.rounds):
            d = 0 if (i & 1) == 0 else taps - 1
            upload_fir(scpi, taps, d, gain_q30=0x20000000)
        rec.wait(timeout=4)
        p.wait(timeout=4)
        rx = np.fromfile(rx_path, dtype=np.int32).reshape(-1, 2)[:, 0].astype(np.float64)
        core = rx[len(rx)//8: len(rx) - len(rx)//8]
        win = 4800
        ratios = []
        for k in range(0, len(core) - win, win // 2):
            seg = core[k:k + win] / float((1 << 31) * amp)
            ratios.append(float(np.sqrt(np.mean(seg * seg)) * np.sqrt(2.0)))
        peak = float(np.max(np.abs(core)) / ((1 << 31) * amp))
        lo, hi = min(ratios), max(ratios)
        ok = (len(ratios) >= 3 and 0.43 <= lo and hi <= 0.57
              and 0.46 <= float(np.median(ratios)) <= 0.54)
        print(f"EQ-LIVE-UPLOAD err={err!r} windows={len(ratios)} "
              f"gain_min={lo:.3f} gain_med={float(np.median(ratios)):.3f} "
              f"gain_max={hi:.3f} peak_raw={peak:.3f} -> {'PASS' if ok else 'FAIL'}")
    finally:
        if p is not None:
            try: p.wait(timeout=4)
            except Exception: p.kill()
        for cmd in ("DIAG:I2S:LOOPback 0", "EQ:STATe 0", "EQ:KERnel:DEFault",
                    "SRC:STATe 1", "DIAG:SRC:PHASE 8"):
            try: scpi.send(cmd)
            except Exception: pass
        scpi.close()
        for fp in (tx.name, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)
    print("EQ-LIVE-UPLOAD-GATE", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
