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
    hi_mask = (freqs >= 5000.0) & (freqs <= 17000.0)
    hi_max = float(np.max(mag[hi_mask]))
    return pk_f, pk_db, margin, hi_max
