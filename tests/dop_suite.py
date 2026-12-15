"""DoP qualification suite: acoustic DoP64/DoP128 loopback and PCM<->DoP switching.

DoP is legal only on the 44.1 kHz high-rate carriers: DoP64 at 176.4 kHz and
DoP128 at 352.8 kHz. All other supported rates must stay PCM even when the
host stream carries DoP markers.
"""
import os
import subprocess
import tempfile
import time

import numpy as np

from common.audio import analyze_wav_fft, bounce_rate, save_fft_plot, make_sine_stereo
from common.scpi import RATE_TABLE, upload_fir

DOP_CARRIERS = {176400: "DoP64", 352800: "DoP128"}


def _dop_words16(fs, amp=0.5):
    """Second-order 1-bit sigma-delta of a 1 kHz tone, 16 bits/frame, 10 ms loop."""
    dsd_rate = fs * 16
    n10 = dsd_rate // 100
    t = np.arange(n10, dtype=np.float64) / dsd_rate
    x = amp * np.sin(2.0 * np.pi * 1000.0 * t)
    bits = np.zeros(n10, dtype=np.uint8)
    s1 = s2 = 0.0
    for i in range(n10):
        y = 1.0 if s2 >= 0.0 else -1.0
        bits[i] = 1 if y > 0 else 0
        e = x[i] - y
        s1 += e
        s2 += s1 + e
    b16 = bits.reshape(-1, 16)
    weights = (1 << np.arange(15, -1, -1, dtype=np.uint32))
    return (b16 * weights).sum(axis=1).astype(np.uint32)


def make_dop_stream(fs, nframes, amp=0.5):
    """Interleaved int32 stereo DoP stream with 0x05/0xFA markers in byte 3.

    Starts on marker 0x05 so a contiguous segment re-arms the lib_xua ladder
    exactly like a fresh playback.
    """
    w16 = _dop_words16(fs, amp=amp)
    reps = (nframes + len(w16) - 1) // len(w16)
    w = np.tile(w16, reps)[:nframes]
    idx = np.arange(nframes)
    markers = np.where((idx & 1) == 0, np.uint32(0x05), np.uint32(0xFA))
    dop = ((markers << 24) | (w << 8)).astype("<i4")
    return np.column_stack([dop, dop]).ravel()


def _write_tmp(arr, suffix=".raw"):
    f = tempfile.NamedTemporaryFile(suffix=suffix, delete=False)
    arr.tofile(f)
    f.close()
    return f.name


def _query_mode(scpi):
    r = scpi.query("DAC:CLocK?").split(",")
    return int(r[4]) if len(r) >= 5 else -1


def _modes_while(scpi, dac_dev, fs, raw_path, n_queries=4, first_delay=0.55):
    p = subprocess.Popen(
        ["aplay", "-D", dac_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", raw_path],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    modes = []
    try:
        time.sleep(first_delay)
        for _ in range(n_queries):
            if p.poll() is not None:
                break
            modes.append(_query_mode(scpi))
            time.sleep(0.08)
    finally:
        try:
            p.wait(timeout=8)
        except Exception:
            p.kill()
            p.wait()
    return modes


def test_dop_acoustic(scpi, dac_dev, mic_dev, fs, eq_on, plot_path=None):
    """DoP64/DoP128 acoustic loopback with 1 kHz DSD payload, like the PCM rows."""
    label = DOP_CARRIERS[fs]
    max_taps = dict((r[0], r[2]) for r in RATE_TABLE)[fs]
    scpi.send("SRC:STATe 0")
    scpi.send(f"EQ:STATe {1 if eq_on else 0}")
    if not eq_on:
        scpi.send("EQ:KERnel:DEFault")
    bounce_rate(dac_dev, fs)
    err = upload_fir(scpi, max_taps, 0, gain_q30=0x20000000) if eq_on else '0,"No error"'

    raw = _write_tmp(make_dop_stream(fs, int(fs * 4.0), amp=0.65))
    wav = raw + ".mic.wav"
    try:
        p = subprocess.Popen(
            ["aplay", "-D", dac_dev, "-f", "S32_LE", "-c", "2",
             "-r", str(fs), "-t", "raw", raw],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.55)
        modes = []
        for _ in range(3):
            if p.poll() is not None:
                break
            modes.append(_query_mode(scpi))
            time.sleep(0.08)
        subprocess.run(
            ["arecord", "-D", mic_dev, "-f", "S16_LE", "-c", "1",
             "-r", "48000", "-d", "1", wav],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        if p.poll() is None:
            modes.append(_query_mode(scpi))
        p.wait(timeout=8)
        pk_f, pk_db, margin, hi_max = analyze_wav_fft(wav, target_hz=1000.0)
        ok = (
            err.startswith("0,")
            and len(modes) > 0
            and all(m == 1 for m in modes)
            and (995.0 <= pk_f <= 1005.0)
            and (margin > 30.0)
            and (hi_max < -90.0)
        )
        if plot_path:
            title = (f"DoP Acoustic FFT | {label} fs={fs} Hz | "
                     f"{'EQ' if eq_on else 'ST'} | pk={pk_f:.1f}Hz "
                     f"margin={margin:.1f}dB hi={hi_max:.1f}dB modes={modes}")
            save_fft_plot(wav, plot_path, title, ok, target_hz=1000.0)
        detail = f"modes={modes} pk={pk_f:.1f}Hz {margin:.1f}dB / {hi_max:.0f}dB"
        return ok, detail
    finally:
        for fp in (raw, wav):
            if os.path.exists(fp):
                os.unlink(fp)


def _switch_stream(fs, seg_s=1.0):
    """PCM, DoP, PCM, DoP, PCM in one continuous stream: starts in PCM state."""
    n = int(fs * seg_s)
    pcm = make_sine_stereo(fs, seg_s, freq_hz=1000.0, amp=0.5)
    dop = make_dop_stream(fs, n, amp=0.5)
    return np.concatenate([pcm, dop, pcm, dop, pcm])


def test_switch_matrix(scpi, dac_dev, fs):
    """One continuous stream, PCM -> DoP -> PCM -> DoP -> PCM, querying dsdMode."""
    seg_s = 1.0
    stream = _switch_stream(fs, seg_s=seg_s)
    raw = _write_tmp(stream)
    dur = 5.0 * seg_s
    p = subprocess.Popen(
        ["aplay", "-D", dac_dev, "-f", "S32_LE", "-c", "2",
         "-r", str(fs), "-t", "raw", raw],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    samples = []
    t0 = time.time()
    try:
        while time.time() - t0 < dur - 0.15:
            if p.poll() is not None:
                break
            try:
                m = _query_mode(scpi)
                samples.append(m)
            except Exception:
                pass
            time.sleep(0.03)
        try:
            p.wait(timeout=6)
        except Exception:
            p.kill()
            p.wait()
    finally:
        if os.path.exists(raw):
            os.unlink(raw)
    # Collapse consecutive duplicates to inspect the switch pattern.
    seq = []
    for m in samples:
        if not seq or seq[-1] != m:
            seq.append(m)
    if fs in DOP_CARRIERS:
        ok = seq == [0, 1, 0, 1, 0]
        want = "[0,1,0,1,0]"
    else:
        ok = seq == [0]
        want = "[0]"
    return ok, f"seq={seq} want={want} n={len(samples)}"


def run_suite(scpi, dac_dev, mic_dev, rates=None, plot_dir=None):
    results = []
    scpi.send("SRC:STATe 0")
    scpi.send("EQ:STATe 0")
    scpi.send("EQ:KERnel:DEFault")
    try:
        for fs in (176400, 352800):
            if rates and fs not in rates:
                continue
            label = DOP_CARRIERS[fs]
            for eq_on in (False, True):
                plot_path = None
                if plot_dir:
                    plot_path = os.path.join(
                        plot_dir, f"fft_{fs}_dop_{'eq' if eq_on else 'st'}.png")
                ok, detail = test_dop_acoustic(
                    scpi, dac_dev, mic_dev, fs, eq_on=eq_on, plot_path=plot_path)
                results.append((
                    f"{label} acoustic {fs} Hz {'EQ' if eq_on else 'ST'}",
                    ok,
                    detail,
                ))
        all_rates = [r[0] for r in RATE_TABLE] if rates is None else rates
        for fs in all_rates:
            if fs not in [r[0] for r in RATE_TABLE]:
                continue
            scpi.send("EQ:STATe 0")
            scpi.send("EQ:KERnel:DEFault")
            scpi.send("SRC:STATe 0")
            bounce_rate(dac_dev, fs)
            ok, detail = test_switch_matrix(scpi, dac_dev, fs)
            tag = DOP_CARRIERS.get(fs, "PCM-only")
            results.append((f"PCM<->DoP switch {fs} Hz ({tag})", ok, detail))
    finally:
        try:
            scpi.send("EQ:STATe 0")
            scpi.send("EQ:KERnel:DEFault")
            scpi.send("SRC:STATe 0")
        except Exception:
            pass
    return results
