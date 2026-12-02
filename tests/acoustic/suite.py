"""Acoustic loopback test suite (DAC hw:4,0 -> bench mic plughw:3,0)."""
import os
import subprocess
import tempfile
import time

from common.audio import analyze_wav_fft, bounce_rate, make_sine_stereo
from common.scpi import RATE_TABLE, upload_fir


def test_case(scpi, dac_dev, mic_dev, fs, src_on, eq_on, taps):
    scpi.send(f"SRC:STATe {1 if src_on else 0}")
    scpi.send(f"EQ:STATe {1 if eq_on else 0}")
    if not eq_on:
        scpi.send("EQ:KERnel:DEFault")
    bounce_rate(dac_dev, fs)

    tx = make_sine_stereo(fs, dur_s=2.4, freq_hz=1000.0, amp=0.707)
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    wav_path = tx_path + ".wav"
    try:
        p = subprocess.Popen(
            ["aplay", "-D", dac_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.30)
        # -6 dB gain proof when EQ is ON (h[0] = 0.5 in Q30)
        err = upload_fir(scpi, taps, 0, gain_q30=0x20000000) if eq_on else '0,"No error"'
        time.sleep(0.25)
        subprocess.run(
            ["arecord", "-D", mic_dev, "-f", "S16_LE", "-c", "1", "-r", "48000", "-d", "1", wav_path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        p.wait()
        pk_f, pk_db, margin, hi_max = analyze_wav_fft(wav_path, target_hz=1000.0)
        ok = err.startswith("0,") and (995.0 <= pk_f <= 1005.0) and (margin > 30.0) and (hi_max < -65.0)
        return ok, f"{margin:.1f}dB / {hi_max:.0f}dB"
    finally:
        for fp in (tx_path, wav_path):
            if os.path.exists(fp):
                os.unlink(fp)


def run_suite(scpi, dac_dev, mic_dev, rates=None):
    rows = []
    selected = [r for r in RATE_TABLE if (not rates or r[0] in rates)]
    for fs, _ratio, max_taps in selected:
        c1 = test_case(scpi, dac_dev, mic_dev, fs, src_on=False, eq_on=False, taps=max_taps)
        c2 = test_case(scpi, dac_dev, mic_dev, fs, src_on=False, eq_on=True, taps=max_taps)
        c3 = test_case(scpi, dac_dev, mic_dev, fs, src_on=True, eq_on=False, taps=max_taps)
        c4 = test_case(scpi, dac_dev, mic_dev, fs, src_on=True, eq_on=True, taps=max_taps)
        rows.append((fs, max_taps, c1, c2, c3, c4))
    return rows
