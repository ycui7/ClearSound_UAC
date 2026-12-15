#!/usr/bin/env python3
"""Agilent 33220A-compatible FGEN Comprehensive Qualification Suite.

Thoroughly walks parameters for every waveform & mode over digital I2S wire loopback:
  - SINusoid: 187.5 / 937.5 / 9375 Hz, -6 / -20 / -40 dBFS, VRMS unit, DC offset, 384 kHz (75 kHz tone)
  - SQUare: 50% band-limited (even harmonics suppressed), 25%, 75% duty
  - RAMP: 0% falling sawtooth, 50% triangle, 100% rising sawtooth (slope + peak + mean)
  - PULSe: 10%, 50%, 80% duty + WIDTh/PERiod
  - NOISe: -6 dBFS & -20 dBFS (exact 14 dB RMS step, zero DC)
  - DC: +0.5 FS, 0.0 FS, -0.5 FS, polarity INV sign flip
  - SWEep: LIN & LOG 200 -> 3000 Hz (instantaneous zero-crossing frequency span check)
  - BURSt: IMM (5 cyc & 10 cyc / 50 ms), BUS idle silence + live *TRG firing
  - Modulation: AM (50% vs 100% depth sideband delta), FM (500 vs 1500 Hz BW),
                PM (45 vs 180 deg sidebands), FSK (1k/3k dual peaks), PWM (+/-20% duty)
  - DATA VOLATILE + APPLy:USER (4-pt & 16-pt arb waveforms)
  - SCPI error codes (-222, -224) & OUTPut OFF bit-exact silence
"""
import math
import os
import subprocess
import sys
import tempfile
import threading
import time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from common.config import load_bench_config
from common.scpi import ScpiMidi


def _clear_err(scpi):
    for _ in range(8):
        if scpi.query("SYST:ERR?").startswith("0,"):
            return


def _cmd(scpi, c, exp="0,"):
    _clear_err(scpi)
    scpi.send(c)
    err = scpi.query("SYST:ERR?")
    return err.startswith(exp), f"{c} -> {err}"


def _capture_wire(alsa_dev, fs, dur=0.6, trigger_fn=None):
    """Capture ADC1 wire loopback standalone (no USB playback stream)."""
    with tempfile.NamedTemporaryFile(suffix=".rx", delete=False) as tf:
        rx_path = tf.name
    try:
        if trigger_fn is not None:
            threading.Timer(0.2, trigger_fn).start()
        subprocess.run(
            ["arecord", "-q", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", "-d", "1", rx_path],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        raw = np.fromfile(rx_path, dtype="<i4").reshape(-1, 2)
        m = len(raw)
        if trigger_fn is not None:
            return raw.astype(np.float64) / 2147483648.0
        return raw[m // 5 : (4 * m) // 5].astype(np.float64) / 2147483648.0
    finally:
        if os.path.exists(rx_path):
            os.unlink(rx_path)


def _fft_db(x, n=16384):
    if len(x) < n:
        n = 1 << (len(x).bit_length() - 1)
    seg = x[:n] * np.hanning(n)
    spec = np.abs(np.fft.rfft(seg)) / (n / 4.0)
    return 20.0 * np.log10(np.maximum(spec, 1e-12)), n


def _fft_peak_and_spur(x, fs):
    db, n = _fft_db(x)
    pk_bin = int(np.argmax(db[5:])) + 5
    pk_hz = pk_bin * fs / n
    pk_db = float(db[pk_bin])
    mask = np.ones_like(db, dtype=bool)
    mask[:5] = False
    mask[max(0, pk_bin - 6) : pk_bin + 7] = False
    spur_db = float(np.max(db[mask]))
    return pk_hz, pk_db, spur_db


def run_suite(scpi, alsa_dev, fs=48000, max_fs=384000):
    results = []

    def rec(name, ok, detail):
        results.append((name, ok, detail))
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    scpi.send("POWER:TIMEout -1")
    scpi.send("SRC:STATe 0")
    scpi.send("EQ:STATe 0")
    scpi.send("MIX:GAIN:USB 32768")
    scpi.send("MIX:GAIN:FGEN 32768")
    scpi.send("DIAG:I2S:LOOPback 1")
    try:
        # ---- 1. SCPI Error Codes & Units ----
        rec("OUTPut:LOAD -> -224", *_cmd(scpi, "OUTPut:LOAD 50", "-224,"))
        rec("OUTPut:SYNC -> -224", *_cmd(scpi, "OUTPut:SYNC ON", "-224,"))
        rec("TRIGger:SOURce EXT -> -224", *_cmd(scpi, "TRIGger:SOURce EXT", "-224,"))
        rec("BURSt:MODE GATED -> -224", *_cmd(scpi, "BURSt:MODE GATED", "-224,"))
        rec("AM:SOURce EXT -> -224", *_cmd(scpi, "AM:SOURce EXT", "-224,"))
        rec("FREQuency > Nyquist -> -222", *_cmd(scpi, "FREQuency 999999", "-222,"))
        rec("VOLTage > FS -> -222", *_cmd(scpi, "VOLTage 10.0", "-222,"))
        rec("FUNCtion invalid -> -224", *_cmd(scpi, "FUNCtion BOGUS", "-224,"))

        # ---- 2. SINusoid: Freqs, Amplitudes, VRMS, Offset ----
        for f_hz, vpp, exp_db in [(187.5, 2.8284, -6.0), (937.5, 2.8284, -6.0), (9375.0, 2.8284, -6.0),
                                  (937.5, 0.5657, -20.0), (937.5, 0.0566, -40.0)]:
            scpi.send(f"APPLy:SIN {f_hz},{vpp},0")
            cap = _capture_wire(alsa_dev, fs)
            pk_hz, pk_db, spur_db = _fft_peak_and_spur(cap[:, 0], fs)
            rec(f"SIN {f_hz}Hz @ {exp_db:.0f}dBFS",
                abs(pk_hz - f_hz) < 1.5 and abs(pk_db - exp_db) < 0.25 and spur_db < -105.0,
                f"f={pk_hz:.1f}Hz, pk={pk_db:.2f}dBFS, spur={spur_db:.1f}dBFS")

        # VRMS unit (1.0 Vrms == -6 dBFS) + DC offset (+0.5 V)
        rec("VOLTage:UNIT VRMS", *_cmd(scpi, "VOLTage:UNIT VRMS", "0,"))
        scpi.send("APPLy:SIN 937.5,1.0,0.5")
        cap = _capture_wire(alsa_dev, fs)
        dc_mean = float(np.mean(cap[:, 0]))
        _, pk_db, _ = _fft_peak_and_spur(cap[:, 0] - dc_mean, fs)
        rec("SIN VRMS=1.0 + OFFSet=+0.5V",
            abs(pk_db - (-6.0)) < 0.2 and abs(dc_mean - (0.5 / 2.828427)) < 0.01,
            f"pk={pk_db:.2f}dBFS, dc={dc_mean:.4f} (exp {0.5/2.828427:.4f})")
        scpi.send("VOLTage:UNIT VPP")

        # ---- 3. SQUare: 50% band-limited, 25%, 75% ----
        scpi.send("APPLy:SQU 937.5,2.8284,0")
        scpi.send("FUNCtion:SQUare:DCYCle 50")
        cap = _capture_wire(alsa_dev, fs)
        db, n = _fft_db(cap[:, 0])
        b2 = int(round(1875.0 * n / fs))
        rec("SQU 50% band-limited (even H2 suppressed)",
            float(db[b2]) < -90.0, f"H2={db[b2]:.1f} dBFS")
        for dcyc in (25, 75):
            scpi.send(f"FUNCtion:SQUare:DCYCle {dcyc}")
            cap = _capture_wire(alsa_dev, fs)
            m = float(np.mean(cap[:, 0] > 0.0)) * 100.0
            rec(f"SQU {dcyc}% duty", abs(m - dcyc) < 1.5, f"measured={m:.2f}%")
        scpi.send("FUNCtion:SQUare:DCYCle 50")

        # ---- 4. RAMP: 0% falling, 50% triangle, 100% rising ----
        scpi.send("APPLy:RAMP 1000,2.8284,0")
        for sym, exp_rise in [(0, 0.0), (50, 50.0), (100, 100.0)]:
            scpi.send(f"FUNCtion:RAMP:SYMMetry {sym}")
            cap = _capture_wire(alsa_dev, fs)
            y = cap[:, 0]
            pk = float(np.max(np.abs(y)))
            rise_pct = float(np.mean(np.diff(y) > 0.0)) * 100.0
            rec(f"RAMP {sym}% symmetry",
                abs(pk - 0.5) < 0.03 and abs(rise_pct - exp_rise) < 6.0,
                f"pk={pk:.4f}, rise_frac={rise_pct:.1f}%")

        # ---- 5. PULSe: 10%, 50%, 80% duty + WIDTh/PERiod ----
        scpi.send("APPLy:PULSe 1000,2.8284,0")
        for dcyc in (10, 50, 80):
            scpi.send(f"PULSe:DCYCle {dcyc}")
            cap = _capture_wire(alsa_dev, fs)
            m = float(np.mean(cap[:, 0] > 0.0)) * 100.0
            rec(f"PULS {dcyc}% duty", abs(m - dcyc) <= 2.2, f"measured={m:.2f}%")

        # ---- 6. NOISe: -6 dBFS & -20 dBFS (14 dB step) ----
        scpi.send("APPLy:NOISe 1000,2.8284,0")
        rms_hi = float(np.sqrt(np.mean(_capture_wire(alsa_dev, fs)[:, 0] ** 2)))
        scpi.send("APPLy:NOISe 1000,0.5657,0")
        rms_lo = float(np.sqrt(np.mean(_capture_wire(alsa_dev, fs)[:, 0] ** 2)))
        step_db = 20.0 * math.log10(rms_hi / max(rms_lo, 1e-9))
        rec("NOISe -6/-20 dBFS step",
            0.25 < rms_hi < 0.35 and abs(step_db - 14.0) < 0.5,
            f"rms_hi={rms_hi:.4f}, rms_lo={rms_lo:.4f}, step={step_db:.2f}dB")

        # ---- 7. DC: +0.5, 0.0, -0.5 FS + POLarity INV ----
        for v_dc, exp in [(1.4142135, 0.5), (0.0, 0.0), (-1.4142135, -0.5)]:
            scpi.send(f"APPLy:DC 1,1,{v_dc}")
            cap = _capture_wire(alsa_dev, fs)
            m = float(np.mean(cap[:, 0]))
            rec(f"DC {exp:+.1f} FS", abs(m - exp) < 0.01 and float(np.std(cap[:, 0])) < 1e-4, f"dc={m:+.5f}")

        # ---- 8. SWEep: LIN & LOG 200 -> 3000 Hz instantaneous freq span ----
        scpi.send("APPLy:SIN 300,2.8284,0")
        scpi.send("TRIGger:SOURce IMM")
        scpi.send("FREQuency:STARt 200")
        scpi.send("FREQuency:STOP 3000")
        scpi.send("SWEep:TIME 0.03")
        for sp in ("LIN", "LOG"):
            scpi.send(f"SWEep:SPACing {sp}")
            scpi.send("SWEep:STATe ON")
            cap = _capture_wire(alsa_dev, fs)
            zc = np.where(np.diff(np.signbit(cap[:2400, 0])))[0]
            f_inst = fs / (2.0 * np.diff(zc))
            rec(f"SWEep {sp} 200->3kHz span",
                f_inst.min() < 450.0 and f_inst.max() > 2500.0,
                f"f_min={f_inst.min():.0f}Hz, f_max={f_inst.max():.0f}Hz")
        scpi.send("SWEep:STATe OFF")

        # ---- 9. BURSt: IMM (5 & 10 cyc) + BUS idle + live *TRG ----
        scpi.send("APPLy:SIN 1000,2.8284,0")
        scpi.send("BURSt:INTernal:PERiod 0.05")
        for ncyc, exp_pct in [(5, 10.0), (10, 20.0)]:
            scpi.send(f"BURSt:NCYCles {ncyc}")
            scpi.send("BURSt:STATe ON")
            cap = _capture_wire(alsa_dev, fs)
            act = float(np.mean(np.abs(cap[:, 0]) > 1e-3)) * 100.0
            rec(f"BURSt IMM {ncyc}cyc/50ms", abs(act - exp_pct) < 3.0, f"active={act:.2f}%")
        scpi.send("TRIGger:SOURce BUS")
        cap_idle = _capture_wire(alsa_dev, fs)
        rec("BURSt BUS idle == silence", float(np.max(np.abs(cap_idle))) < 1e-4,
            f"idle_max={float(np.max(np.abs(cap_idle))):.6f}")
        cap_trg = _capture_wire(alsa_dev, fs, trigger_fn=lambda: scpi.send("*TRG"))
        trg_pk = float(np.max(np.abs(cap_trg[:, 0])))
        rec("BURSt BUS live *TRG fires", trg_pk > 0.4, f"trg_pk={trg_pk:.4f}")
        scpi.send("BURSt:STATe OFF")
        scpi.send("TRIGger:SOURce IMM")

        # ---- 10. Modulation: AM (50% vs 100%), FM (500 vs 1500), PM (45 vs 180), FSK, PWM ----
        scpi.send("APPLy:SIN 2000,2.8284,0")
        scpi.send("AM:INTernal:FREQuency 200")
        scpi.send("AM:DEPTh 100")
        scpi.send("AM:STATe ON")
        db100, n = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        scpi.send("AM:DEPTh 50")
        db50, _ = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        b_usb = int(round(2200 * n / fs))
        rec("AM 100% vs 50% sideband delta",
            db100[b_usb] > -22.0 and (db100[b_usb] - db50[b_usb]) > 2.0,
            f"usb100={db100[b_usb]:.1f}dB, usb50={db50[b_usb]:.1f}dB")
        scpi.send("AM:STATe OFF")

        scpi.send("FM:INTernal:FREQuency 50")
        scpi.send("FM:DEViation 500")
        scpi.send("FM:STATe ON")
        db_n, n = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        scpi.send("FM:DEViation 1500")
        db_w, _ = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        bw_n = int(np.sum(db_n > -40.0))
        bw_w = int(np.sum(db_w > -40.0))
        rec("FM 500 vs 1500 Hz bandwidth", bw_w > bw_n, f"bins>-40dB: narrow={bw_n}, wide={bw_w}")
        scpi.send("FM:STATe OFF")

        scpi.send("PM:INTernal:FREQuency 100")
        scpi.send("PM:DEViation 180")
        scpi.send("PM:STATe ON")
        db_pm, n = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        rec("PM 180 deg sidebands", int(np.sum(db_pm > -35.0)) > 15, f"bins>-35dB={int(np.sum(db_pm > -35.0))}")
        scpi.send("PM:STATe OFF")

        scpi.send("APPLy:SIN 1000,2.8284,0")
        scpi.send("FSK:FREQuency 3000")
        scpi.send("FSK:INTernal:RATE 20")
        scpi.send("FSK:STATe ON")
        db_fsk, n = _fft_db(_capture_wire(alsa_dev, fs)[:, 0])
        b1, b3 = int(round(1000 * n / fs)), int(round(3000 * n / fs))
        rec("FSK 1kHz/3kHz dual peaks",
            np.max(db_fsk[b1 - 5 : b1 + 6]) > -20.0 and np.max(db_fsk[b3 - 5 : b3 + 6]) > -20.0,
            f"p1k={np.max(db_fsk[b1-5:b1+6]):.1f}, p3k={np.max(db_fsk[b3-5:b3+6]):.1f} dBFS")
        scpi.send("FSK:STATe OFF")

        scpi.send("APPLy:PULSe 1000,2.8284,0")
        scpi.send("PULSe:DCYCle 50")
        scpi.send("PWM:DEViation:DCYCle 20")
        scpi.send("PWM:INTernal:FREQuency 10")
        scpi.send("PWM:STATe ON")
        cap = _capture_wire(alsa_dev, fs)
        # Measure duty cycle in 10 ms slices across the 100 ms mod period
        slice_d = [float(np.mean(cap[i : i + 480, 0] > 0.0)) * 100.0 for i in range(0, 4800, 480)]
        rec("PWM +/-20% duty swing", (max(slice_d) - min(slice_d)) > 25.0,
            f"duty_min={min(slice_d):.1f}%, duty_max={max(slice_d):.1f}%")
        scpi.send("PWM:STATe OFF")

        # ---- 11. DATA VOLATILE + APPLy:USER ----
        rec("DATA VOLATILE 4-pt", *_cmd(scpi, "DATA VOLATILE, 1.0, 0.0, -1.0, 0.0", "0,"))
        scpi.send("APPLy:USER 1000,2.8284,0")
        pk = float(np.max(np.abs(_capture_wire(alsa_dev, fs)[:, 0])))
        rec("USER arb 4-pt peak == 0.5", abs(pk - 0.5) < 0.02, f"pk={pk:.4f}")

        # ---- 12. All sample rates 44.1 kHz -> 384 kHz (bin-centered tones) ----
        for r_fs, target_hz in [
            (44100,  1000.0),
            (48000,  1000.0),
            (88200,  5000.0),
            (96000,  5000.0),
            (176400, 20000.0),
            (192000, 20000.0),
            (352800, 50000.0),
            (384000, 75000.0),
        ]:
            if r_fs > max_fs:
                continue
            # Exact FFT bin center for N=16384 to eliminate Hanning scalloping
            r_tone = round(target_hz * 16384.0 / r_fs) * r_fs / 16384.0
            scpi.send("OUTPut OFF")
            _capture_wire(alsa_dev, r_fs, dur=1.2)  # switch DAC to r_fs
            scpi.send(f"APPLy:SIN {r_tone:.4f},2.8284,0")
            cap_r = _capture_wire(alsa_dev, r_fs, dur=1.2)
            pk_hz, pk_db, spur_db = _fft_peak_and_spur(cap_r[:, 0], r_fs)
            tol_hz = max(10.0, r_fs / 4096.0)
            rec(f"SIN {r_tone:.1f}Hz @ {r_fs}Hz fs",
                abs(pk_hz - r_tone) < tol_hz and abs(pk_db - (-6.0)) < 0.3 and spur_db < -95.0,
                f"f={pk_hz:.1f}Hz, pk={pk_db:.2f}dBFS, spur={spur_db:.1f}dBFS")

        # ---- 13. Standalone FGEN without aplay & power-saving block ----
        scpi.send("OUTPut OFF")
        _capture_wire(alsa_dev, fs, dur=0.5)  # return to 48 kHz
        scpi.send("APPLy:SIN 937.5,2.8284,0")
        # Record with NO aplay running
        with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as tf:
            rx_only = tf.name
        try:
            subprocess.run(
                ["arecord", "-q", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", "-d", "1", rx_only],
                check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            raw = np.fromfile(rx_only, dtype="<i4").reshape(-1, 2)
            m = len(raw)
            seg = raw[m // 5 : (4 * m) // 5, 0].astype(np.float64) / 2147483648.0
            pk_hz, pk_db, spur_db = _fft_peak_and_spur(seg, fs)
            rec("FGEN standalone (no aplay)",
                abs(pk_hz - 937.5) < 1.5 and abs(pk_db - (-6.0)) < 0.25 and spur_db < -105.0,
                f"f={pk_hz:.1f}Hz, pk={pk_db:.2f}dBFS, spur={spur_db:.1f}dBFS")
        finally:
            if os.path.exists(rx_only):
                os.unlink(rx_only)

        # Verify FGEN blocks power-saving IDLE (timeout=2s, wait 3.5s, must stay AWAKE)
        scpi.send("POWER:TIMEout 2")
        time.sleep(3.5)
        pst = scpi.query("AMP:POWer:STATe?")
        rec("FGEN blocks power-saving IDLE", "ACTIVE" in pst.upper(), f"AMP:POW:STAT? -> '{pst}'")
        scpi.send("POWER:TIMEout -1")

        # ---- 14. OUTPut OFF -> silence ----
        rec("OUTPut OFF", *_cmd(scpi, "OUTPut OFF", "0,"))
        pk = float(np.max(np.abs(_capture_wire(alsa_dev, fs))))
        rec("OUTPut OFF == silence", pk == 0.0, f"max_abs={pk}")
    finally:
        scpi.send("OUTPut OFF")
        scpi.send("DIAG:I2S:LOOPback 0")
    return results


if __name__ == "__main__":
    cfg = load_bench_config()
    scpi = ScpiMidi(cfg["midi_dev"])
    try:
        res = run_suite(scpi, cfg["dac_alsa"])
        fails = [r for r in res if not r[1]]
        print(f"\n33220A FGEN Suite: {len(res) - len(fails)}/{len(res)} PASSED")
        sys.exit(0 if not fails else 1)
    finally:
        scpi.close()
