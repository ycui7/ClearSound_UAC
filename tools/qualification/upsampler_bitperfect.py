#!/usr/bin/env python3
"""
ClearSound DAC — End-to-End Bit-Perfect & SRC Phase-Traversal Qualification Test
Requires hard-wired I2S loopback (DATA DAC0 pin 14 -> DATA ADC1 pin 32 routed to USB mic).

Tests:
  1. Native rates (352.8 kHz, 384 kHz) with max-length 192-tap pure-delay VPU FIR EQ:
     verifies 0 differing bits on both L and R across ~350k+ stereo frames.
  2. Upsampled rates (192 kHz 2x, 96 kHz 4x, 48 kHz 8x) with SRC active:
     traverses all DEBUG:SRC:PHASe 0..(ratio-1) phases on a deterministic periodic
     impulse train and verifies 0 period-to-period bit diffs and 0 L==R bit diffs
     across the full reconstructed 384 kHz wire waveform.
"""
import argparse
import base64
import os
import select
import struct
import subprocess
import sys
import tempfile
import time
import numpy as np


class ScpiMidi:
    def __init__(self, dev="/dev/snd/midiC4D0"):
        self.fd = os.open(dev, os.O_RDWR | os.O_NONBLOCK)

    def query(self, cmd, timeout=1.0):
        while select.select([self.fd], [], [], 0.01)[0]:
            os.read(self.fd, 4096)
        os.write(self.fd, b"\xf0\x7e" + (cmd + "\n").encode() + b"\xf7")
        buf = bytearray()
        t0 = time.time()
        while time.time() - t0 < timeout:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if r:
                buf.extend(os.read(self.fd, 4096))
                if b"\xf7" in buf:
                    s = buf.find(b"\xf0\x7e")
                    e = buf.find(b"\xf7", s)
                    if s >= 0 and e > s:
                        return buf[s + 2 : e].decode(errors="replace").strip()
        return "<timeout>"

    def send(self, cmd):
        os.write(self.fd, b"\xf0\x7e" + (cmd + "\n").encode() + b"\xf7")
        time.sleep(0.05)

    def close(self):
        os.close(self.fd)


def upload_delay_fir(scpi, taps, delay):
    words = [0] * taps
    words[delay] = 0x40000000  # 1.0 in Q30
    chunk = 256
    for off in range(0, taps, chunk):
        c = min(chunk, taps - off)
        b64 = base64.b64encode(struct.pack(f"<{c}i", *words[off : off + c])).decode()
        scpi.send(f'EQ:KERnel:LOAD {taps},{off},{c},"{b64}"')
    return scpi.query("SYST:ERR?")


def test_native_bitperfect(scpi, alsa_dev, fs, taps=192, delay=95):
    n = fs * 2
    rng = np.random.default_rng(12345)
    tx_l = rng.integers(-(2**22), 2**22, size=n, dtype=np.int32) << 8
    tx_r = rng.integers(-(2**22), 2**22, size=n, dtype=np.int32) << 8
    tx = np.column_stack([tx_l, tx_r]).ravel()
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    rx_path = tx_path + ".rx"
    try:
        p = subprocess.Popen(
            ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.25)
        err = upload_delay_fir(scpi, taps, delay)
        time.sleep(0.15)
        subprocess.run(
            ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", "-d", "1", rx_path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        p.wait()
        rx = np.fromfile(rx_path, dtype=np.int32).reshape(-1, 2)
        rx_l, rx_r = rx[:, 0], rx[:, 1]
        mid = len(rx_l) // 2
        needle = rx_l[mid : mid + 16]
        cands = np.where(tx_l == needle[0])[0]
        match_off = None
        for idx in cands:
            if idx + 16 <= len(tx_l) and np.array_equal(tx_l[idx : idx + 16], needle):
                match_off = idx - mid
                break
        if match_off is None:
            print(f"[FAIL] native fs={fs:6d} EQ({taps}t) err={err}: no exact alignment")
            return False
        s0 = max(4096, -match_off)
        s1 = min(len(rx_l) - 4096, len(tx_l) - match_off)
        diff_l = int(np.count_nonzero(rx_l[s0:s1] != tx_l[s0 + match_off : s1 + match_off]))
        diff_r = int(np.count_nonzero(rx_r[s0:s1] != tx_r[s0 + match_off : s1 + match_off]))
        ok = (diff_l == 0) and (diff_r == 0) and err.startswith("0,")
        tag = "PASS" if ok else "FAIL"
        print(f"[{tag}] native fs={fs:6d} EQ({taps}t, d={delay}) | frames={s1-s0} | diff_L={diff_l} diff_R={diff_r}")
        return ok
    finally:
        for fp in (tx_path, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)


def test_upsampled_phases(scpi, alsa_dev, fs, ratio, period=256):
    scpi.send("EQ:KERnel:DEFault")
    n = fs * (ratio + 4)
    sig = np.zeros(n, dtype=np.int32)
    sig[::period] = 0x40000000
    tx = np.column_stack([sig, sig]).ravel()
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    p = subprocess.Popen(
        ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.35)
    phases_l, phases_r, period_diffs = [], [], []
    try:
        for ph in range(ratio):
            _ = scpi.query(f"DEBUG:SRC:PHASe {ph}")
            time.sleep(0.05)
            rx_path = f"{tx_path}.p{ph}"
            subprocess.run(
                ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", "-d", "1", rx_path],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=True,
            )
            rx = np.fromfile(rx_path, dtype=np.int32).reshape(-1, 2)
            os.unlink(rx_path)
            seg_l = rx[16384 : 16384 + period, 0]
            seg_r = rx[16384 : 16384 + period, 1]
            seg_l2 = rx[16384 + period : 16384 + 2 * period, 0]
            period_diffs.append(int(np.count_nonzero(seg_l != seg_l2)))
            pk = int(np.argmax(np.abs(seg_l)))
            phases_l.append(np.roll(seg_l, period // 2 - pk))
            phases_r.append(np.roll(seg_r, period // 2 - pk))
    finally:
        p.terminate()
        p.wait()
        if os.path.exists(tx_path):
            os.unlink(tx_path)

    full_l = np.zeros(period * ratio, dtype=np.int32)
    full_r = np.zeros(period * ratio, dtype=np.int32)
    for ph in range(ratio):
        full_l[ph::ratio] = phases_l[ph]
        full_r[ph::ratio] = phases_r[ph]
    lr_diff = int(np.count_nonzero(full_l != full_r))
    ok = all(d == 0 for d in period_diffs) and (lr_diff == 0) and (np.count_nonzero(full_l) > 0)
    tag = "PASS" if ok else "FAIL"
    print(f"[{tag}] upsamp fs={fs:6d} ({ratio}x -> {fs*ratio} Hz) | period_diffs={period_diffs} | L==R_diff={lr_diff}/{len(full_l)}")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--alsa", default="hw:4,0", help="ALSA device for DAC/ADC1 loopback")
    ap.add_argument("--midi", default="/dev/snd/midiC4D0", help="Raw MIDI device for SCPI")
    args = ap.parse_args()

    scpi = ScpiMidi(args.midi)
    try:
        scpi.send("POWER:TIMEout -1")
        scpi.send("EQ:STATe 1")
        results = []
        for fs in (352800, 384000):
            results.append(test_native_bitperfect(scpi, args.alsa, fs, taps=192, delay=95))
        for fs, ratio in ((192000, 2), (96000, 4), (48000, 8)):
            results.append(test_upsampled_phases(scpi, args.alsa, fs, ratio))
        scpi.send("DEBUG:SRC:PHASe AUTO")
    finally:
        scpi.close()

    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
