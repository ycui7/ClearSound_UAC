#!/usr/bin/env python3
"""
ClearSound DAC — Fast MCLK / Sample-Rate Switch Stress Test
Rapidly switches between 44.1kHz and 48kHz families (and 48k->48k dummy
re-opens) with both SRC=ON and SRC=OFF, verifying the device never deadlocks
(SCPI alive, SRC blocks advancing, non-zero audio on ADC1 wire loopback).
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from common.scpi import ScpiMidi
from common.audio import make_sine_stereo


def play_burst(alsa_dev, fs, dur_s):
    tx = make_sine_stereo(fs, dur_s=dur_s, freq_hz=1000.0, amp=0.5)
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        p = f.name
        tx.tofile(f)
    try:
        r = subprocess.run(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", p],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=max(5.0, dur_s + 4.0),
            check=False,
        )
        return r.returncode == 0
    finally:
        if os.path.exists(p):
            os.unlink(p)


def verify_alive(scpi, alsa_dev, fs, expect_src_blocks=True):
    idn = scpi.query("*IDN?")
    if "ClearSound" not in idn:
        return False, f"SCPI dead: {idn}"

    st0 = scpi.query("SRC:STATe?")
    try:
        blk0 = int(st0.split(",")[-1])
    except Exception:
        return False, f"Bad SRC:STATe? '{st0}'"

    tx = make_sine_stereo(fs, dur_s=0.6, freq_hz=1000.0, amp=0.5)
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        txp = f.name
        tx.tofile(f)
    try:
        p = subprocess.Popen(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", txp],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.15)
        raw = subprocess.check_output(
            ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-d", "1", "-t", "raw"],
            stderr=subprocess.DEVNULL,
            timeout=5.0,
        )
        p.wait(timeout=5.0)
    finally:
        if os.path.exists(txp):
            os.unlink(txp)

    rx = np.frombuffer(raw, dtype=np.int32).reshape(-1, 2)
    pk = int(np.max(np.abs(rx)))
    st1 = scpi.query("SRC:STATe?")
    try:
        blk1 = int(st1.split(",")[-1])
    except Exception:
        blk1 = blk0

    if pk == 0:
        return False, f"SILENT output (pk=0, blk {blk0}->{blk1}, st={st1})"
    if expect_src_blocks and blk1 <= blk0:
        return False, f"SRC WEDGED (blk {blk0}->{blk1}, pk={pk}, st={st1})"
    return True, f"OK (pk={pk}, blk +{blk1 - blk0})"


def main():
    ap = argparse.ArgumentParser()
    from common.config import load_bench_config
    cfg = load_bench_config()
    ap.add_argument("--dac", default=cfg["dac_alsa"])
    ap.add_argument("--midi", default=cfg["midi_dev"])
    ap.add_argument("--cycles", type=int, default=30, help="Number of rapid switch cycles per mode")
    ap.add_argument("--burst-ms", type=int, default=40, help="Burst duration per switch (ms)")
    args = ap.parse_args()

    scpi = ScpiMidi(args.midi)
    scpi.send("POWER:TIMEout -1")
    scpi.send("DIAG:I2S:LOOPback 1")
    seq = [44100, 48000, 48000, 44100, 88200, 96000, 176400, 192000, 44100, 48000]
    dur_s = args.burst_ms / 1000.0
    all_ok = True
    try:
        for src_on in (True, False):
            mode = "SRC=ON" if src_on else "SRC=OFF"
            scpi.send(f"SRC:STATe {1 if src_on else 0}")
            scpi.send("EQ:STATe 0")
            print(f"\n=== Stress {mode}: {args.cycles} rapid switches ({args.burst_ms} ms bursts) ===")
            for i in range(args.cycles):
                fs = seq[i % len(seq)]
                ok_play = play_burst(args.dac, fs, dur_s)
                if not ok_play:
                    print(f"  [cycle {i+1}] FAIL: aplay failed at {fs} Hz")
                    all_ok = False
                    break
                if (i + 1) % 10 == 0 or i == args.cycles - 1:
                    chk_fs = 48000 if (i % 2 == 0) else 44100
                    ok, msg = verify_alive(scpi, args.dac, chk_fs, expect_src_blocks=src_on)
                    print(f"  [cycle {i+1:2d}/{args.cycles}] check @{chk_fs}Hz -> {'PASS' if ok else 'FAIL'}: {msg}")
                    if not ok:
                        all_ok = False
                        break
    finally:
        scpi.send("DIAG:I2S:LOOPback 0")
        scpi.close()

    print(f"\nSTRESS RESULT: {'PASS' if all_ok else 'FAIL'}")
    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
