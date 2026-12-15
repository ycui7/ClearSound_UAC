#!/usr/bin/env python3
"""DoP + tile[0] EQ bypass gate.

Plays a valid DoP64 stream (marker 0x05/0xFA in byte 3 for lib_xua and in
bytes 0/2 for the app-level DOP_MARK) at 176.4 kHz and reads back the live
wire dsdMode from DAC:CLocK? field 4 (0=PCM, 1=DoP, 2=native).

Legs:
  1. EQ off (positive control): lib_xua must latch DoP (dsdMode == 1).
  2. EQ on with a loaded tile[0] kernel: the tile[0] EQ must NOT destroy the
     DoP markers; lib_xua must still latch (dsdMode == 1).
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


def make_dop_raw(fs=176400, secs=2.0):
    nfr = int(fs * secs)
    n = np.arange(nfr, dtype=np.int64)
    m = np.where((n & 1) == 0, 0x05, 0xFA).astype(np.uint32)
    # byte3=marker (lib_xua), byte0==byte2=marker (app DOP_MARK), byte1=data
    d = np.where((n & 2) == 0, 0x55, 0xAA).astype(np.uint32)
    w = (m << 24) | (m << 16) | (d << 8) | m
    st = np.column_stack([w, w]).astype(np.uint32).ravel()
    f = tempfile.NamedTemporaryFile(suffix=".raw", delete=False)
    st.tofile(f)
    f.close()
    return f.name


def eq_gain_probe(scpi, alsa_dev, fs):
    """Play a 1 kHz sine at -20 dBFS with the loaded kernel and measure the
    ADC1 wire-loopback RMS/input RMS ratio. A gain-0.5 kernel must read ~0.5;
    ~1.0 means the tile[0] EQ is not engaged and the DoP result is not valid."""
    n = int(fs * 2.4)
    t = np.arange(n, dtype=np.float64) / fs
    amp = 0.1 * (1 << 31)
    s = np.round(amp * np.sin(2 * np.pi * 1000.0 * t)).astype(np.int32)
    st = np.column_stack([s, s]).astype(np.int32).ravel()
    tx = tempfile.NamedTemporaryFile(suffix=".raw", delete=False)
    st.tofile(tx)
    tx.close()
    rx_path = tx.name + ".rx"
    try:
        p = subprocess.Popen(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", tx.name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.30)
        subprocess.run(
            ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", "-d", "1", rx_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        p.wait(timeout=4)
        rx = np.fromfile(rx_path, dtype=np.int32).reshape(-1, 2)[:, 0].astype(np.float64)
        inp = s[4096:4096 + 20000].astype(np.float64)
        mid = len(rx) // 2
        seg = rx[mid:mid + 20000]
        return float(np.sqrt(np.mean(seg * seg)) / (np.sqrt(np.mean(inp * inp)) + 1e-9))
    finally:
        for fp in (tx.name, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)


def mono_eq_gain(scpi, alsa_dev, fs, taps):
    """Play a 1 kHz tone with identical L and R channels (mono-like), upload a
    gain-0.5 kernel live and return the ADC1 loopback RMS ratio. Catches a DoP
    detector that false-triggers on repeated marker bytes in real audio."""
    scpi.send("SRC:STATe 0")
    scpi.send("EQ:STATe 1")
    scpi.send("EQ:KERnel:DEFault")
    bounce_rate(alsa_dev, fs)
    n = int(fs * 2.4)
    t = np.arange(n, dtype=np.float64) / fs
    amp = 0.1 * (1 << 31)
    s = np.round(amp * np.sin(2 * np.pi * 1000.0 * t)).astype(np.int32)
    st = np.column_stack([s, s]).astype(np.int32).ravel()
    tx = tempfile.NamedTemporaryFile(suffix=".raw", delete=False)
    st.tofile(tx)
    tx.close()
    rx_path = tx.name + ".rx"
    try:
        scpi.send("DIAG:I2S:LOOPback 1")
        p = subprocess.Popen(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", tx.name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.30)
        upload_fir(scpi, taps, taps // 2 - 1, gain_q30=0x20000000)
        time.sleep(0.25)
        rx = capture(alsa_dev, fs, rx_path)
        p.wait(timeout=4)
        rxl = rx[:, 0].astype(np.float64)
        inp = s[4096:4096 + 20000].astype(np.float64)
        mid = len(rxl) // 2
        seg = rxl[mid:mid + 20000]
        return float(np.sqrt(np.mean(seg * seg)) / (np.sqrt(np.mean(inp * inp)) + 1e-9))
    finally:
        try:
            scpi.send("DIAG:I2S:LOOPback 0")
        except Exception:
            pass
        for fp in (tx.name, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)


def capture(alsa_dev, fs, path):
    subprocess.run(
        ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", "-d", "1", path],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    return np.fromfile(path, dtype=np.int32).reshape(-1, 2)


def read_dsd_modes(scpi, alsa_dev, fs, raw_path, need=5):
    p = subprocess.Popen(
        ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", raw_path],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    modes = []
    t0 = time.time()
    time.sleep(0.45)
    while p.poll() is None and len(modes) < need and time.time() - t0 < 4.0:
        r = scpi.query("DAC:CLocK?")
        try:
            parts = r.split(",")
            if len(parts) >= 5:
                modes.append(int(parts[4]))
        except Exception:
            pass
        time.sleep(0.08)
    try:
        p.wait(timeout=3)
    except Exception:
        p.kill()
        p.wait()
    err = ""
    if p.stderr is not None:
        err = p.stderr.read().decode(errors="replace").strip()
    return modes, err


def main():
    cfg = load_bench_config()
    ap = argparse.ArgumentParser()
    ap.add_argument("--dac", default=cfg["dac_alsa"])
    ap.add_argument("--midi", default=cfg["midi_dev"])
    ap.add_argument("--fs", type=int, default=176400)
    args = ap.parse_args()

    raw = make_dop_raw(args.fs)
    scpi = ScpiMidi(args.midi)
    ok_all = True
    try:
        scpi.send("EQ:KERnel:DEFault")
        scpi.send("SRC:STATe 0")

        scpi.send("EQ:STATe 0")
        bounce_rate(args.dac, args.fs)
        modes_off, err_off = read_dsd_modes(scpi, args.dac, args.fs, raw)
        off_latched = any(m == 1 for m in modes_off)
        print(f"DoP EQ-off (control): dsdMode={modes_off} latched={off_latched} aplay_err={err_off!r}")
        ok_all &= off_latched

        scpi.send("EQ:STATe 1")
        bounce_rate(args.dac, args.fs)
        # Gain-0.5 kernel: MUST alter the marker bytes if the tile[0] EQ is
        # really in the path (a unity-delay impulse leaves markers intact).
        up_err = upload_fir(scpi, 192, 95, gain_q30=0x20000000)
        print(f"EQ kernel upload: {up_err!r}")
        scpi.send("DIAG:I2S:LOOPback 1")
        ratio = eq_gain_probe(scpi, args.dac, args.fs)
        scpi.send("DIAG:I2S:LOOPback 0")
        eq_active = 0.44 <= ratio <= 0.56
        print(f"EQ tile[0] engaged probe: loopback gain={ratio:.3f} active={eq_active}")
        ok_all &= eq_active
        modes_on, err_on = read_dsd_modes(scpi, args.dac, args.fs, raw)
        on_latched = any(m == 1 for m in modes_on)
        print(f"DoP EQ-on  (tile0):   dsdMode={modes_on} latched={on_latched} aplay_err={err_on!r}")
        ok_all &= on_latched

        # Non-DoP control: mono-like 1 kHz audio must never trigger bypass.
        for mono_fs, mono_taps in ((176400, 192), (384000, 64)):
            r = mono_eq_gain(scpi, args.dac, mono_fs, mono_taps)
            good = 0.44 <= r <= 0.56
            print(f"EQ mono-tone {mono_fs} Hz: gain={r:.3f} active={good}")
            ok_all &= good
    finally:
        try:
            scpi.send("EQ:STATe 0")
            scpi.send("EQ:KERnel:DEFault")
            scpi.send("SRC:STATe 1")
            scpi.send("DIAG:SRC:PHASE 8")
        except Exception:
            pass
        scpi.close()
        try:
            os.unlink(raw)
        except OSError:
            pass

    print("DOP-GATE", "PASS" if ok_all else "FAIL")
    return 0 if ok_all else 1


if __name__ == "__main__":
    sys.exit(main())
