"""Shared waveform generation, ALSA capture/playback, and FFT analysis helpers."""
import os
import subprocess
import tempfile
import time
import wave
import numpy as np


def make_zero_mean_prbs(n, seed):
    """Zero-mean 24-bit MSB-aligned signed int32 PRBS (exact 0.0 DC)."""
    rng = np.random.default_rng(seed)
    half = n // 2
    vals = rng.integers(-(2**22), 2**22, size=half, dtype=np.int32)
    paired = np.concatenate([vals, -vals])
    rng.shuffle(paired)
    return paired << 8


def make_sine_stereo(fs, dur_s, freq_hz=1000.0, amp=0.5):
    n = int(fs * dur_s)
    t = np.arange(n, dtype=np.float64) / fs
    sig = (amp * (2**31 - 1) * np.sin(2.0 * np.pi * freq_hz * t)).astype(np.int32)
    return np.column_stack([sig, sig]).ravel()


def bounce_rate(alsa_dev, cur_fs):
    """Briefly open an alternate rate so USB UAC2 sends a fresh SET_CUR(cur_fs) next."""
    alt_fs = 44100 if cur_fs != 44100 else 48000
    zeros = np.zeros(int(alt_fs * 0.05) * 2, dtype=np.int32)
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        path = f.name
        zeros.tofile(f)
    try:
        subprocess.run(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(alt_fs), "-t", "raw", path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
    finally:
        if os.path.exists(path):
            os.unlink(path)
    time.sleep(0.05)


def analyze_wav_fft(wav_path, target_hz=1000.0):
    """Return (peak_hz, peak_db, margin_db, hi_5_17k_db) for a mono S16_LE 48 kHz WAV."""
    with wave.open(wav_path, "rb") as w:
        fs = w.getframerate()
        data = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).astype(np.float64) / 32768.0
    win = np.hanning(len(data))
    spec = np.fft.rfft(data * win)
    mag = 20.0 * np.log10(np.abs(spec) / (np.sum(win) / 2.0) + 1e-12)
    freqs = np.fft.rfftfreq(len(data), 1.0 / fs)
    pk_idx = int(np.argmax(mag[10:])) + 10
    pk_f, pk_db = float(freqs[pk_idx]), float(mag[pk_idx])
    mask = (freqs >= 100.0) & ((freqs < target_hz - 100.0) | (freqs > target_hz + 100.0)) & (freqs <= 20000.0)
    margin = pk_db - float(np.max(mag[mask]))
    hi_mask = (freqs >= 5000.0) & (freqs <= 15000.0)
    hi_max = float(np.max(mag[hi_mask]))
    return pk_f, pk_db, margin, hi_max


def save_fft_plot(wav_path, out_png, title, passed, target_hz=1000.0):
    """Render a clean 0–24 kHz FFT spectrum PNG to disk as a release record."""
    from PIL import Image, ImageDraw

    with wave.open(wav_path, "rb") as w:
        fs = w.getframerate()
        data = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).astype(np.float64) / 32768.0
    win = np.hanning(len(data))
    spec = np.fft.rfft(data * win)
    mag = 20.0 * np.log10(np.abs(spec) / (np.sum(win) / 2.0) + 1e-12)
    freqs = np.fft.rfftfreq(len(data), 1.0 / fs)

    W, H = 900, 400
    ml, mr, mt, mb = 64, 24, 38, 42
    pw, ph = W - ml - mr, H - mt - mb
    f_max = min(24000.0, fs / 2.0)
    db_min, db_max = -120.0, 0.0

    img = Image.new("RGB", (W, H), (255, 255, 255))
    dr = ImageDraw.Draw(img)

    def fx(f):
        return ml + int(round((f / f_max) * pw))

    def fy(db):
        c = max(db_min, min(db_max, db))
        return mt + int(round((db_max - c) / (db_max - db_min) * ph))

    # Grid
    for db in range(-120, 1, 20):
        y = fy(db)
        dr.line([(ml, y), (ml + pw, y)], fill=(230, 230, 230), width=1)
        dr.text((8, y - 6), f"{db:4d} dB", fill=(80, 80, 80))
    for khz in range(0, int(f_max // 1000) + 1, 2):
        x = fx(khz * 1000.0)
        dr.line([(x, mt), (x, mt + ph)], fill=(230, 230, 230), width=1)
        dr.text((x - 10, mt + ph + 8), f"{khz}k", fill=(80, 80, 80))

    # 5-15 kHz -90 dB limit line
    dr.line([(fx(5000.0), fy(-90.0)), (fx(15000.0), fy(-90.0))], fill=(220, 60, 60), width=2)
    dr.text((fx(5200.0), fy(-90.0) - 14), "-90 dB limit (5-15 kHz)", fill=(200, 40, 40))

    # Spectrum polyline (downsample to 1 point per pixel using max-hold so spurs never vanish)
    pts = []
    for px in range(pw):
        f0 = (px / pw) * f_max
        f1 = ((px + 1) / pw) * f_max
        i0 = int(np.searchsorted(freqs, f0))
        i1 = max(i0 + 1, int(np.searchsorted(freqs, f1)))
        if i0 < len(mag):
            peak_db = float(np.max(mag[i0:min(i1, len(mag))]))
            pts.append((ml + px, fy(peak_db)))
    if len(pts) > 1:
        dr.line(pts, fill=(25, 95, 200), width=1)

    # Frame + title + PASS/FAIL badge
    dr.rectangle([(ml, mt), (ml + pw, mt + ph)], outline=(60, 60, 60), width=1)
    dr.text((ml, 12), title, fill=(20, 20, 20))
    badge_col = (20, 140, 60) if passed else (200, 30, 30)
    dr.rectangle([(W - mr - 68, 8), (W - mr, 28)], fill=badge_col)
    dr.text((W - mr - 54, 12), "PASS" if passed else "FAIL", fill=(255, 255, 255))

    os.makedirs(os.path.dirname(out_png), exist_ok=True)
    img.save(out_png)
