"""Bit-perfect wire loopback test suite (DATA DAC0 -> pin 32 ADC1 -> USB mic hw:4,0)."""
import os
import subprocess
import tempfile
import time
import numpy as np

from common.audio import bounce_rate, make_zero_mean_prbs
from common.scpi import RATE_TABLE, upload_fir


def test_native(scpi, alsa_dev, fs, src_on, eq_on, taps=192, delay=95, gain_q30=0x40000000, swap_lr=False):
    scpi.send(f"SRC:STATe {1 if src_on else 0}")
    scpi.send(f"EQ:STATe {1 if eq_on else 0}")
    if not eq_on:
        scpi.send("EQ:KERnel:DEFault")
    bounce_rate(alsa_dev, fs)

    n = fs * 2
    tx_l = make_zero_mean_prbs(n, seed=12345)
    tx_r = make_zero_mean_prbs(n, seed=67890)
    tx = np.column_stack([tx_r, tx_l] if swap_lr else [tx_l, tx_r]).ravel()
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
        err = upload_fir(scpi, taps, delay, gain_q30=gain_q30) if eq_on else '0,"No error"'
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
            return False, "no align"
        s0 = max(4096, -match_off)
        s1 = min(len(rx_l) - 4096, len(tx_l) - match_off)
        diff_l = int(np.count_nonzero(rx_l[s0:s1] != tx_l[s0 + match_off : s1 + match_off]))
        diff_r = int(np.count_nonzero(rx_r[s0:s1] != tx_r[s0 + match_off : s1 + match_off]))
        ok = (diff_l == 0) and (diff_r == 0) and err.startswith("0,")
        return ok, f"{s1-s0}f, {diff_l}/{diff_r}"
    finally:
        for fp in (tx_path, rx_path):
            if os.path.exists(fp):
                os.unlink(fp)


def test_upsampled(scpi, alsa_dev, fs, ratio, eq_on, taps, period=256, stuck_phase=False):
    scpi.send("SRC:STATe 1")
    scpi.send(f"EQ:STATe {1 if eq_on else 0}")
    if not eq_on:
        scpi.send("EQ:KERnel:DEFault")
    bounce_rate(alsa_dev, fs)

    p_l = make_zero_mean_prbs(period, seed=11111)
    p_r = make_zero_mean_prbs(period, seed=22222)
    reps = (fs * (ratio + 5)) // period + 1
    tx = np.column_stack([np.tile(p_l, reps), np.tile(p_r, reps)]).ravel()
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tx_path = f.name
        tx.tofile(f)
    p = subprocess.Popen(
        ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.30)
    err = upload_fir(scpi, taps, taps // 2 - 1) if eq_on else '0,"No error"'
    time.sleep(0.15)
    phases_l, phases_r = [], []
    pdiffs_l, pdiffs_r = [], []
    try:
        for ph in range(ratio):
            req_ph = 0 if stuck_phase else ph
            _ = scpi.query(f"DEBUG:SRC:PHASe {req_ph}")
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
            pdiffs_l.append(int(np.count_nonzero(seg_l != rx[16384 + period : 16384 + 2 * period, 0])))
            pdiffs_r.append(int(np.count_nonzero(seg_r != rx[16384 + period : 16384 + 2 * period, 1])))
            pk = int(np.argmax(np.abs(seg_l)))
            phases_l.append(np.roll(seg_l, -pk))
            phases_r.append(np.roll(seg_r, -pk))
    finally:
        scpi.send("DEBUG:SRC:PHASe AUTO")
        p.terminate()
        p.wait()
        if os.path.exists(tx_path):
            os.unlink(tx_path)

    distinct = len({ph.tobytes() for ph in phases_l})
    lr_diff = all(not np.array_equal(l, r) for l, r in zip(phases_l, phases_r))
    ok = (
        err.startswith("0,")
        and all(d == 0 for d in pdiffs_l)
        and all(d == 0 for d in pdiffs_r)
        and distinct == ratio
        and lr_diff
        and np.count_nonzero(phases_l[0]) > 0
    )
    return ok, f"{distinct}/{ratio}ph, pd={max(pdiffs_l + pdiffs_r)}"


def run_suite(scpi, alsa_dev, rates=None, src_enabled=True):
    scpi.send("DIAG:I2S:LOOPback 1")
    rows = []
    selected = [r for r in RATE_TABLE if (not rates or r[0] in rates)]
    try:
        for fs, ratio, max_taps in selected:
            c1 = test_native(scpi, alsa_dev, fs, src_on=False, eq_on=False)
            c2 = test_native(scpi, alsa_dev, fs, src_on=False, eq_on=True, taps=max_taps, delay=max_taps // 2 - 1)
            if not src_enabled:
                c3 = (True, "N/A (600M)")
                c4 = (True, "N/A (600M)")
            elif ratio == 1:
                c3 = test_native(scpi, alsa_dev, fs, src_on=True, eq_on=False)
                c4 = test_native(scpi, alsa_dev, fs, src_on=True, eq_on=True, taps=max_taps, delay=max_taps // 2 - 1)
            else:
                c3 = test_upsampled(scpi, alsa_dev, fs, ratio, eq_on=False, taps=max_taps)
                c4 = test_upsampled(scpi, alsa_dev, fs, ratio, eq_on=True, taps=max_taps)
            rows.append((fs, max_taps, c1, c2, c3, c4))
    finally:
        scpi.send("DIAG:I2S:LOOPback 0")
    return rows


def run_fault_checks(scpi, alsa_dev, src_enabled=True):
    scpi.send("DIAG:I2S:LOOPback 1")
    fs_chk = 384000 if src_enabled else 192000
    results = []
    try:
        f1 = not test_native(scpi, alsa_dev, fs_chk, src_on=False, eq_on=True, taps=192, delay=95, gain_q30=0x20000000)[0]
        results.append(("Fault 1 (-6 dB EQ gain mismatch)", f1, "CAUGHT" if f1 else "MISSED"))
        f2 = not test_native(scpi, alsa_dev, fs_chk, src_on=False, eq_on=True, taps=192, delay=95, swap_lr=True)[0]
        results.append(("Fault 2 (L/R swap)", f2, "CAUGHT" if f2 else "MISSED"))
        if src_enabled:
            f3 = not test_upsampled(scpi, alsa_dev, 192000, ratio=2, eq_on=False, taps=192, stuck_phase=True)[0]
            results.append(("Fault 3 (stuck SRC phase)", f3, "CAUGHT" if f3 else "MISSED"))
        err4 = upload_fir(scpi, 2049, 1024)
        f4 = err4.startswith("-224")
        results.append(("Fault 4 (over-limit taps 2049)", f4, f"{'CAUGHT' if f4 else 'MISSED'} ({err4})"))
    finally:
        scpi.send("DIAG:I2S:LOOPback 0")
    return results


def run_mixer_gain_checks(scpi, alsa_dev, fs=48000):
    """Verify MIX:GAIN:USB at 0 dB (bit-perfect), -6 dB (fails naive BP, exact 0.5x), -20 dB."""
    results = []
    scpi.send("DIAG:I2S:LOOPback 1")
    scpi.send("SRC:STATe 0")
    scpi.send("EQ:STATe 0")
    scpi.send("EQ:KERnel:DEFault")
    try:
        # 1. 0 dB (32768): must be bit-perfect
        scpi.send("MIX:GAIN:USB 32768")
        ok0, info0 = test_native(scpi, alsa_dev, fs, src_on=False, eq_on=False)
        results.append(("MIX:GAIN:USB 0 dB (32768) bit-perfect", ok0, f"{'PASS' if ok0 else 'FAIL'} ({info0})"))

        # 2. -6 dB (16384): must FAIL naive bit-perfect AND match -6.02 dB RMS
        scpi.send("MIX:GAIN:USB 16384")
        ok6_naive, _ = test_native(scpi, alsa_dev, fs, src_on=False, eq_on=False)
        bounce_rate(alsa_dev, fs)
        n_tx = int(fs * 1.0)
        tx_l = make_zero_mean_prbs(n_tx, seed=7001)
        tx_r = make_zero_mean_prbs(n_tx, seed=7002)
        tx_inter = np.column_stack([tx_l, tx_r]).ravel()
        with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
            tx_path = f.name
            tx_inter.tofile(f)
        try:
            p = subprocess.Popen(
                ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            time.sleep(0.15)
            raw6 = subprocess.check_output(
                ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-d", "1", "-t", "raw"],
                stderr=subprocess.DEVNULL,
            )
            p.wait()
        finally:
            if os.path.exists(tx_path):
                os.unlink(tx_path)
        rx6 = np.frombuffer(raw6, dtype=np.int32).reshape(-1, 2)
        rms_tx = float(np.sqrt(np.mean((tx_l.astype(np.float64)) ** 2)))
        rms_rx6 = float(np.sqrt(np.mean((rx6[4096:-4096, 0].astype(np.float64)) ** 2)))
        db6 = 20.0 * np.log10((rms_rx6 + 1e-12) / (rms_tx + 1e-12))
        ok6 = (not ok6_naive) and (-6.2 <= db6 <= -5.8)
        results.append((
            "MIX:GAIN:USB -6 dB (16384) fails naive BP & -6.0 dB",
            ok6,
            f"{'PASS' if ok6 else 'FAIL'} (naive_bp={'FAIL' if not ok6_naive else 'PASS'}, {db6:.2f} dB)",
        ))

        # 3. -20 dB (3277): must measure -20.0 +/- 0.2 dB
        scpi.send("MIX:GAIN:USB 3277")
        bounce_rate(alsa_dev, fs)
        with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
            tx_path = f.name
            tx_inter.tofile(f)
        try:
            p = subprocess.Popen(
                ["aplay", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-t", "raw", tx_path],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            time.sleep(0.15)
            raw20 = subprocess.check_output(
                ["arecord", "-D", alsa_dev, "-f", "S32_LE", "-c", "2", "-r", str(fs), "-d", "1", "-t", "raw"],
                stderr=subprocess.DEVNULL,
            )
            p.wait()
        finally:
            if os.path.exists(tx_path):
                os.unlink(tx_path)
        rx20 = np.frombuffer(raw20, dtype=np.int32).reshape(-1, 2)
        rms_rx20 = float(np.sqrt(np.mean((rx20[4096:-4096, 0].astype(np.float64)) ** 2)))
        db20 = 20.0 * np.log10((rms_rx20 + 1e-12) / (rms_tx + 1e-12))
        ok20 = (-20.2 <= db20 <= -19.8)
        results.append((
            "MIX:GAIN:USB -20 dB (3277) attenuation",
            ok20,
            f"{'PASS' if ok20 else 'FAIL'} ({db20:.2f} dB)",
        ))
    finally:
        scpi.send("MIX:GAIN:USB 32768")
        scpi.send("DIAG:I2S:LOOPback 0")
    return results
