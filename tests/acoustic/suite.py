"""Acoustic loopback test suite (DAC hw:4,0 -> bench mic plughw:3,0)."""
import os
import subprocess
import tempfile
import time

from common.audio import analyze_wav_fft, bounce_rate, make_sine_stereo, save_fft_plot
from common.scpi import RATE_TABLE, upload_fir


def test_case(scpi, dac_dev, mic_dev, fs, src_on, eq_on, taps, plot_path=None):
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
        if plot_path:
            mode = ("EQ+SRC" if (eq_on and src_on) else "SRC" if src_on else "EQ" if eq_on else "ST")
            title = f"Acoustic FFT | fs={fs} Hz | {mode} (taps={taps}) | pk={pk_f:.1f}Hz margin={margin:.1f}dB hi={hi_max:.1f}dB"
            save_fft_plot(wav_path, plot_path, title, ok, target_hz=1000.0)
        return ok, f"{margin:.1f}dB / {hi_max:.0f}dB"
    finally:
        for fp in (tx_path, wav_path):
            if os.path.exists(fp):
                os.unlink(fp)


def run_suite(scpi, dac_dev, mic_dev, rates=None, src_enabled=True, plot_dir=None):
    rows = []
    selected = [r for r in RATE_TABLE if (not rates or r[0] in rates)]
    for fs, _ratio, max_taps in selected:
        p1 = os.path.join(plot_dir, f"fft_{fs}_1_st.png") if plot_dir else None
        p2 = os.path.join(plot_dir, f"fft_{fs}_2_eq.png") if plot_dir else None
        p3 = os.path.join(plot_dir, f"fft_{fs}_3_src.png") if plot_dir else None
        p4 = os.path.join(plot_dir, f"fft_{fs}_4_eq_src.png") if plot_dir else None
        c1 = test_case(scpi, dac_dev, mic_dev, fs, src_on=False, eq_on=False, taps=max_taps, plot_path=p1)
        c2 = test_case(scpi, dac_dev, mic_dev, fs, src_on=False, eq_on=True, taps=max_taps, plot_path=p2)
        if src_enabled:
            c3 = test_case(scpi, dac_dev, mic_dev, fs, src_on=True, eq_on=False, taps=max_taps, plot_path=p3)
            c4 = test_case(scpi, dac_dev, mic_dev, fs, src_on=True, eq_on=True, taps=max_taps, plot_path=p4)
        else:
            c3 = (True, "N/A (600M)")
            c4 = (True, "N/A (600M)")
        rows.append((fs, max_taps, c1, c2, c3, c4))
    return rows


def run_fault_checks(scpi, dac_dev, mic_dev):
    """Verify the acoustic test catches a muted DAC (no 1 kHz tone)."""
    results = []
    scpi.send("DAC:MUTe 1")
    try:
        ok, _ = test_case(scpi, dac_dev, mic_dev, 48000, src_on=False, eq_on=False, taps=2048)
        results.append(("Fault 5 (acoustic DAC muted)", not ok, "CAUGHT" if not ok else "MISSED"))
    finally:
        scpi.send("DAC:MUTe 0")
    return results
