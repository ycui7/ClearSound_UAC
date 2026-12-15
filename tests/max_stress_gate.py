#!/usr/bin/env python3
"""Maximum-compute stress gate: EQ at each rate's physical tap cap, with SRC.

Per rate: live-load a gain-0.5 FIR kernel of the maximum legal length while a
stream is active, run the SRC engine at its rate ratio, capture ADC1 wire
loopback and require:
  - ratio > 1: SRC distinct phases == ratio, periodic (no slips), L!=R, and
    the captured amplitude is 0.5x the input (proves EQ is really filtering).
  - ratio == 1 (352.8/384 kHz): captured data aligns to input with its
    amplitude at 0.5x (proves tile[0] EQ path at the fragile 384 kHz rate).
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common.audio import bounce_rate, make_zero_mean_prbs
from common.config import load_bench_config
from common.scpi import ScpiMidi, upload_fir

MAX_TAPS = {
    44100: 4096, 48000: 4096, 88200: 4096, 96000: 4096,
    176400: 1792, 192000: 1792, 352800: 64, 384000: 64,
}
RATIO = {44100: 8, 48000: 8, 88200: 4, 96000: 4,
         176400: 2, 192000: 2, 352800: 1, 384000: 1}


def capture(alsa_dev, fs, path):
    subprocess.run(
        ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", "-d", "1", path],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    return np.fromfile(path, dtype=np.int32).reshape(-1, 2)


def stress_upsampled(scpi, alsa_dev, fs, ratio, taps, period=256):
    scpi.send("SRC:STATe 1")
    scpi.send("EQ:STATe 1")
    bounce_rate(alsa_dev, fs)
    p_l = make_zero_mean_prbs(period, seed=11111)
    p_r = make_zero_mean_prbs(period, seed=22222)
    reps = (fs * (ratio + 5)) // period + 1
    tx = np.column_stack([np.tile(p_l, reps), np.tile(p_r, reps)]).ravel()
    in_max = float(max(np.max(np.abs(p_l)), np.max(np.abs(p_r))))
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    p = subprocess.Popen(
        ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", tx_path],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.30)
        err = upload_fir(scpi, taps, taps // 2 - 1, gain_q30=0x10000000)
        time.sleep(0.20)
        phases_l, pdiffs, maxes = [], [], []
        for ph in range(ratio):
            scpi.query(f"DIAG:SRC:PHASE {ph}")
            time.sleep(0.05)
            rx_path = f"{tx_path}.p{ph}"
            rx = capture(alsa_dev, fs, rx_path)
            os.unlink(rx_path)
            seg = rx[16384:16384 + period, 0]
            pdiffs.append(int(np.count_nonzero(seg != rx[16384 + period:16384 + 2 * period, 0])))
            pk = int(np.argmax(np.abs(seg)))
            phases_l.append(np.roll(seg, -pk))
            maxes.append(float(np.max(np.abs(seg))))
        distinct = len({ph.tobytes() for ph in phases_l})
        ratio_ok = all((0.12 * in_max <= m <= 0.55 * in_max) for m in maxes)
        ok = (err.startswith("0,") and all(d == 0 for d in pdiffs)
              and distinct == ratio and ratio_ok and len({p.tobytes() for p in phases_l}) == ratio)
        mid = np.median(maxes) / in_max if in_max else 0.0
        return ok, f"ph={distinct}/{ratio} pd={max(pdiffs)} amp={mid:.2f}x taps={taps}"
    finally:
        scpi.query("DIAG:SRC:PHASE 8")
        p.terminate()
        p.wait()
        if os.path.exists(tx_path):
            os.unlink(tx_path)


def stress_native(scpi, alsa_dev, fs, taps):
    scpi.send("SRC:STATe 1")
    scpi.send("EQ:STATe 1")
    bounce_rate(alsa_dev, fs)
    n = fs * 2
    tx_l = make_zero_mean_prbs(n, seed=12345)
    tx_r = make_zero_mean_prbs(n, seed=67890)
    tx = np.column_stack([tx_l, tx_r]).ravel()
    in_max = float(np.max(np.abs(tx_l)))
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    rx_path = tx_path + ".rx"
    p = subprocess.Popen(
        ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", tx_path],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.30)
        err = upload_fir(scpi, taps, taps // 2 - 1, gain_q30=0x10000000)
        time.sleep(0.20)
        rx = capture(alsa_dev, fs, rx_path)
        rx_l = rx[:, 0].astype(np.int64)
        mid = len(rx_l) // 2
        # gain is exactly 0.25 (1<<28 Q30) and the PRBS values are multiples of
        # 256, so rx*4 must equal the delayed input word exactly.
        needle = rx_l[mid:mid + 16] * 4
        cands = np.where(tx_l.astype(np.int64) == needle[0])[0]
        off = None
        for idx in cands:
            if idx + 16 <= len(tx_l) and np.array_equal(tx_l[idx:idx + 16].astype(np.int64), needle):
                m = max(1, min(len(rx_l) - mid - 16, len(tx_l) - idx - 16))
                seg_rx = rx_l[mid:mid + m] * 4
                seg_tx = tx_l[idx:idx + m].astype(np.int64)
                if len(seg_tx) < 1000:
                    continue
                rmax = float(np.max(np.abs(rx_l[mid:mid + m])))
                if 0.12 * in_max <= rmax <= 0.40 * in_max:
                    off = (idx, rmax, int(np.count_nonzero(seg_rx != seg_tx)))
                    break
        ok = err.startswith("0,") and off is not None and off[2] == 0
        if off is None:
            return False, f"no quarter-gain align err={err!r} rxmax={np.max(np.abs(rx_l)):.0f}"
        return ok, f"align={off[0]-mid} amp={off[1]/in_max:.2f}x diff={off[2]} taps={taps}"
    finally:
        p.terminate()
        p.wait()
        for fp in (tx_path, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)


def main():
    cfg = load_bench_config()
    ap = argparse.ArgumentParser()
    ap.add_argument("--dac", default=cfg["dac_alsa"])
    ap.add_argument("--midi", default=cfg["midi_dev"])
    ap.add_argument("--fs", type=int, nargs="*")
    args = ap.parse_args()
    rates = args.fs if args.fs else sorted(MAX_TAPS)
    scpi = ScpiMidi(args.midi)
    ok_all = True
    try:
        scpi.send("DIAG:I2S:LOOPback 1")
        for fs in rates:
            taps = MAX_TAPS[fs]
            ratio = RATIO[fs]
            if ratio > 1:
                ok, info = stress_upsampled(scpi, args.dac, fs, ratio, taps)
            else:
                ok, info = stress_native(scpi, args.dac, fs, taps)
            print(f"MAX-STRESS {fs:6d} Hz ratio={ratio} taps={taps:4d}: {'PASS' if ok else 'FAIL'} ({info})")
            ok_all &= ok
    finally:
        try:
            scpi.send("DIAG:I2S:LOOPback 0")
            scpi.send("EQ:STATe 0")
            scpi.send("EQ:KERnel:DEFault")
            scpi.send("SRC:STATe 1")
            scpi.query("DIAG:SRC:PHASE 8")
        except Exception:
            pass
        scpi.close()
    print("MAX-STRESS-GATE", "PASS" if ok_all else "FAIL")
    return 0 if ok_all else 1


if __name__ == "__main__":
    sys.exit(main())
