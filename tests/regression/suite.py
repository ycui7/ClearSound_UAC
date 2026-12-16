#!/usr/bin/env python3
"""
ClearSound DAC — Maintained Regression Test Suite (REG-01 .. REG-07)

Every bug fixed during bring-up and release qualification has a dedicated,
automated regression check here so it can never silently return.
Add a new REG-XX check (and update tests/regression/README.md) whenever a bug
is fixed.

Usage:
    /home/ycui/benchy-venv/bin/python3 tests/regression/suite.py
    /home/ycui/benchy-venv/bin/python3 tests/run_all.py --only regression
"""
import argparse
import base64
import tempfile
import os
import subprocess
import sys
import time
import wave
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from bitperfect import suite as bp_suite
from common.config import load_bench_config, stream0_path
from common.scpi import ScpiMidi


def _play_raw(dac, rate, dur_s, freq_hz=0.0, amp=0.5, timeout=5.0):
    """Play a stereo S32_LE sine (or silence if freq_hz==0) burst via aplay."""
    n = int(rate * dur_s)
    if freq_hz > 0.0:
        t = np.arange(n, dtype=np.float64) / rate
        s = (amp * np.sin(2.0 * np.pi * freq_hz * t) * 2147483647.0).astype(np.int32)
        st = np.empty(n * 2, dtype=np.int32)
        st[0::2] = s
        st[1::2] = s
        buf = st.tobytes()
    else:
        buf = bytes(n * 2 * 4)
    p = subprocess.run(
        ["aplay", "-D", dac, "-f", "S32_LE", "-r", str(rate), "-c", "2", "-t", "raw", "-q"],
        input=buf, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout,
    )
    return p.returncode == 0


def _reg_read(scpi, addr):
    if isinstance(addr, str):
        addr = int(addr, 0)
    b64 = base64.b64encode(bytes([addr])).decode("ascii")
    r = scpi.query(f'REGister:READ? "{b64}"').strip().strip('"')
    return base64.b64decode(r)[0]


def reg01_dpll_bw_192k(scpi, dac, src_enabled=True):
    """REG-01: ES9219Q 0x0C DPLL_BW = 0xFA at 256*fs (192k), 0x5A at 48k."""
    if src_enabled:
        scpi.send("SRC:STATe 0")
    scpi.send("DSP:STATe 0")
    _play_raw(dac, 192000, 0.3, freq_hz=1000.0, amp=0.25)
    r192 = _reg_read(scpi, "0x0C")
    _play_raw(dac, 48000, 0.3, freq_hz=1000.0, amp=0.25)
    r48 = _reg_read(scpi, "0x0C")
    ok = (r192 == 0xFA) and (r48 == 0x5A)
    return ok, f"192k:0x{r192:02X}(exp 0xFA), 48k:0x{r48:02X}(exp 0x5A)"


def reg02_128fs_mode_384k(scpi, dac, src_enabled=True):
    """REG-02: ES9219Q 0x0A 128FS_MODE = 0x12 at 384k (or 48k SRC=ON), 0x02 at 48k SRC=OFF."""
    if not src_enabled:
        return True, "SKIP (600MHz max 192kHz)"
    scpi.send("SRC:STATe 0")
    _play_raw(dac, 384000, 0.3, freq_hz=1000.0, amp=0.25)
    r384 = _reg_read(scpi, "0x0A")
    lock384 = _reg_read(scpi, "0x40") & 1
    _play_raw(dac, 48000, 0.3, freq_hz=1000.0, amp=0.25)
    r48 = _reg_read(scpi, "0x0A")
    ok = (r384 == 0x12) and (lock384 == 1) and (r48 == 0x02)
    return ok, f"384k:0x{r384:02X}/lock={lock384}, 48k:0x{r48:02X}"


def reg03_rapid_mclk_switch(scpi, dac, src_enabled=True, cycles=20):
    """REG-03: Rapid 44.1k <-> 48k + 48k -> 48k switches without USB deadlock (SRC ON & OFF)."""
    modes = [1, 0] if src_enabled else [0]
    pattern = [44100, 48000, 48000, 44100]
    for mode in modes:
        if src_enabled:
            scpi.send(f"SRC:STATe {mode}")
        for i in range(cycles):
            rate = pattern[i % len(pattern)]
            try:
                ok = _play_raw(dac, rate, 0.04, freq_hz=0.0, timeout=4.0)
            except subprocess.TimeoutExpired:
                return False, f"DEADLOCK at SRC={mode} cycle={i} rate={rate}"
            if not ok:
                return False, f"aplay rc!=0 at SRC={mode} cycle={i} rate={rate}"
        # Verify audio still streams cleanly after the burst
        try:
            ok = _play_raw(dac, 44100, 0.25, freq_hz=1000.0, amp=0.25, timeout=4.0)
        except subprocess.TimeoutExpired:
            return False, f"POST-BURST DEADLOCK at SRC={mode}"
        if not ok:
            return False, f"post-burst aplay failed at SRC={mode}"
    return True, f"{cycles * len(modes)} switches OK (modes={modes})"


def reg04_idle_wake_immediate_audio(scpi, dac, src_enabled=True):
    """REG-04: First stream after IDLE power-saving wake must unmute (reg7 bit0==0) & handle fs change."""
    if src_enabled:
        scpi.send("SRC:STATe 0")
    try:
        scpi.send("AMP:POWer:TIMeout 5")
        _play_raw(dac, 48000, 0.25, freq_hz=0.0)
        # Wait for IDLE
        idle_ok = False
        for _ in range(18):
            time.sleep(0.5)
            st = scpi.query("AMP:POWer:STATe?")
            if "IDLE" in st.upper():
                idle_ok = True
                break
        if not idle_ok:
            return False, f"did not enter IDLE (state={scpi.query('AMP:POWer:STATe?')})"
        # Immediately wake with a DIFFERENT fs (44.1kHz)
        ok = _play_raw(dac, 44100, 0.35, freq_hz=1000.0, amp=0.25, timeout=5.0)
        if not ok:
            return False, "aplay failed on first stream after IDLE"
        reg7 = _reg_read(scpi, 0x07)
        muted = reg7 & 1
        if muted != 0:
            return False, f"ES9219Q reg 0x07 stuck MUTED (0x{reg7:02X}) after IDLE wake"
        return True, f"IDLE->44.1k wake OK, reg7=0x{reg7:02X} (unmuted)"
    finally:
        scpi.send("AMP:POWer:TIMeout -1")


def reg05_mclk_change_no_pop(scpi, dac, mic, src_enabled=True):
    """REG-05: MCLK change (48k <-> 44.1k) must not emit >+8 dB HPF>2kHz pop over ambient floor."""
    if src_enabled:
        scpi.send("SRC:STATe 0")
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        wav_path = tf.name
    try:
        rec = subprocess.Popen(
            ["arecord", "-D", mic, "-f", "S32_LE", "-r", "48000", "-c", "1", "-d", "4", wav_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        time.sleep(0.4)
        ev_times = []
        t0 = time.time()
        for rate in [48000, 44100, 48000, 44100]:
            ev_times.append(time.time() - t0 + 0.4)
            _play_raw(dac, rate, 0.35, freq_hz=0.0)
            time.sleep(0.15)
        rec.wait()

        with wave.open(wav_path, "rb") as w:
            raw = w.readframes(w.getnframes())
    finally:
        if os.path.exists(wav_path):
            os.unlink(wav_path)
    x = np.frombuffer(raw, dtype=np.int32).astype(np.float64) / 2147483648.0
    X = np.fft.rfft(x)
    f = np.fft.rfftfreq(len(x), 1.0 / 48000.0)
    X[f < 2000.0] = 0
    xh = np.fft.irfft(X, n=len(x))

    amb = float(np.max(np.abs(xh[int(0.05 * 48000):int(0.35 * 48000)])))
    amb_db = 20.0 * np.log10(amb + 1e-12)
    # Check +/- 60 ms around each MCLK switch event
    max_ev_db = -120.0
    for te in ev_times[1:]:
        i0 = max(0, int((te - 0.02) * 48000))
        i1 = min(len(xh), int((te + 0.08) * 48000))
        pk_db = 20.0 * np.log10(float(np.max(np.abs(xh[i0:i1]))) + 1e-12)
        if pk_db > max_ev_db:
            max_ev_db = pk_db
    delta = max_ev_db - amb_db
    ok = delta <= 8.0
    return ok, f"switch_pk={max_ev_db:.1f} dBFS vs ambient={amb_db:.1f} dBFS (delta={delta:+.1f} dB, limit <=+8 dB)"


def reg06_no_dirty_version(scpi):
    """REG-06: Firmware *IDN? must be valid and not have a -dirty suffix on release builds."""
    idn = scpi.query("*IDN?")
    ok = ("clearsound" in idn.lower()) and ("-dirty" not in idn.lower())
    return ok, idn


def _measure_wire_rms(dac, rate=48000):
    """Play 1 kHz stereo sine to dac and capture ADC1 wire loopback RMS (dBFS)."""
    n = int(rate * 1.2)
    t = np.arange(n, dtype=np.float64) / rate
    s = (0.5 * np.sin(2.0 * np.pi * 1000.0 * t) * 2147483647.0).astype(np.int32)
    st = np.empty(n * 2, dtype=np.int32)
    st[0::2] = s
    st[1::2] = s
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as tf:
        raw_path = tf.name
        tf.write(st.tobytes())
    wav_path = raw_path + ".wav"
    try:
        p = subprocess.Popen(
            ["aplay", "-D", dac, "-f", "S32_LE", "-r", str(rate), "-c", "2", "-t", "raw", "-q", raw_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        time.sleep(0.25)
        subprocess.run(
            ["arecord", "-D", dac, "-f", "S32_LE", "-r", str(rate), "-c", "2", "-d", "1", wav_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            check=True,
        )
        p.wait()
        with wave.open(wav_path, "rb") as w:
            raw = w.readframes(w.getnframes())
    finally:
        for fp in (raw_path, wav_path):
            if os.path.exists(fp):
                os.unlink(fp)
    x = np.frombuffer(raw, dtype=np.int32).astype(np.float64).reshape(-1, 2) / 2147483648.0
    seg = x[int(0.15 * rate):int(0.65 * rate), 0]
    return 20.0 * np.log10(float(np.sqrt(np.mean(seg ** 2))) + 1e-12)


def reg07_usb_volume_split(scpi, dac, src_enabled=True):
    """REG-07: USB Master (ch 0) -> ES9219Q DAC reg 0x03 (I2S bit-perfect); Speaker (ch 1,2) -> XMOS mixer (DAC reg unchanged)."""
    card = dac.split(":")[1].split(",")[0] if ":" in dac else "4"
    if src_enabled:
        scpi.send("SRC:STATe 0")
    scpi.send("EQ:STATe 0")
    scpi.send("DIAG:I2S:LOOPback 1")
    try:
        # Baseline: Master=0dB (numid=6 -> 192), Speaker=0dB (numid=5 -> 192,192)
        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "192"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["amixer", "-c", card, "cset", "numid=5", "192,192"], check=True, stdout=subprocess.DEVNULL)
        time.sleep(0.1)
        rms_0 = _measure_wire_rms(dac)
        dac_v0 = _reg_read(scpi, 0x03)

        # 1) Master = -12 dB (144) -> DAC reg 0x03 MUST attenuate, I2S wire MUST stay 100% bit-perfect
        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "144"], check=True, stdout=subprocess.DEVNULL)
        time.sleep(0.1)
        bp_ok, bp_info = bp_suite.test_native(scpi, dac, 48000, src_on=False, eq_on=False)
        dac_vm = _reg_read(scpi, 0x03)
        master_ok = (dac_vm > dac_v0) and bp_ok

        # 2) Restore Master = 0 dB, set Speaker = -6 dB (168,168) -> DAC reg 0x03 MUST stay at dac_v0, I2S wire MUST drop ~-6 dB
        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "192"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["amixer", "-c", card, "cset", "numid=5", "168,168"], check=True, stdout=subprocess.DEVNULL)
        time.sleep(0.1)
        rms_s = _measure_wire_rms(dac)
        dac_vs = _reg_read(scpi, 0x03)
        spk_wire_delta = rms_s - rms_0
        spk_ok = (dac_vs == dac_v0) and (-6.5 <= spk_wire_delta <= -5.5)

        ok = master_ok and spk_ok
        detail = (
            f"Master(-12dB): dac0x03 0x{dac_v0:02X}->0x{dac_vm:02X} bp={'PASS' if bp_ok else 'FAIL'}({bp_info}); "
            f"Speaker(-6dB): dac0x03=0x{dac_vs:02X} wire={spk_wire_delta:+.2f}dB"
        )
        return ok, detail
    finally:
        scpi.send("DIAG:I2S:LOOPback 0")
        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "192"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["amixer", "-c", card, "cset", "numid=5", "192,192"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def reg08_eq_filt_vol_offset_and_persist(scpi, dac, src_enabled=True):
    """REG-08: Verify EQ:FILTer:* synthesis, 1 kHz DAC volume offset (+3 dB), and SYSTem:SAVe/RESet."""
    card = dac.split(":")[1].split(",")[0] if ":" in dac else "2"
    try:
        if src_enabled:
            scpi.send("SRC:STATe 0")
        _play_raw(dac, 48000, 0.2, freq_hz=0.0)
        scpi.send("EQ:FILTer:CLEar")
        scpi.send('EQ:FILTer:ADD "Preamp: -3.0 dB"')
        scpi.send('EQ:FILTer:ADD "Filter 1: ON LSC Fc 100 Hz Gain 3.0 dB Q 0.500"')
        scpi.send("EQ:FILTer:PHASe LIN")
        scpi.send("EQ:FILTer:APPLy 48000")
        time.sleep(1.2)

        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "144"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.15)
        scpi.send("EQ:STATe 0"); time.sleep(0.15)
        r3_0, r15_0 = _reg_read(scpi, 0x03), _reg_read(scpi, 0x0F)
        db_0 = -(r3_0 & 0x1F) - 0.5 * r15_0

        scpi.send("EQ:STATe 1"); time.sleep(0.15)
        r3_1, r15_1 = _reg_read(scpi, 0x03), _reg_read(scpi, 0x0F)
        db_1 = -(r3_1 & 0x1F) - 0.5 * r15_1
        vol_delta = db_1 - db_0

        scpi.send("SYSTem:SAVe"); time.sleep(0.3)
        sav1 = scpi.query("SYSTem:SAVe?").strip()
        scpi.send("SYSTem:RESet"); time.sleep(0.3)
        sav0 = scpi.query("SYSTem:SAVe?").strip()

        ok = (2.5 <= vol_delta <= 3.5) and (sav1 == "1,0,1") and (sav0 == "0,0,0")
        return ok, f"vol_delta={vol_delta:+.1f}dB (exp +3.0), save={sav1}, reset={sav0}"
    finally:
        scpi.send("EQ:STATe 0")
        subprocess.run(["amixer", "-c", card, "cset", "numid=6", "192"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def run_suite(scpi, dac="hw:4,0", mic="plughw:3,0", src_enabled=True, allow_dirty=False):
    results = []
    checks = [
        ("REG-01: 192kHz DPLL_BW (0x0C=0xFA)", lambda: reg01_dpll_bw_192k(scpi, dac, src_enabled)),
        ("REG-02: 384kHz 128FS_MODE (0x0A=0x12)", lambda: reg02_128fs_mode_384k(scpi, dac, src_enabled)),
        ("REG-03: Rapid MCLK/Rate Switch (no deadlock)", lambda: reg03_rapid_mclk_switch(scpi, dac, src_enabled)),
        ("REG-04: IDLE Power-Save Wake + fs Change", lambda: reg04_idle_wake_immediate_audio(scpi, dac, src_enabled)),
        ("REG-05: MCLK-Change Pop Suppression", lambda: reg05_mclk_change_no_pop(scpi, dac, mic, src_enabled)),
        ("REG-07: USB Master(DAC) vs Speaker(Mixer) Split", lambda: reg07_usb_volume_split(scpi, dac, src_enabled)),
        ("REG-08: EQ:FILTer:* + 1kHz Vol Offset + SYSTem:SAVe/RESet", lambda: reg08_eq_filt_vol_offset_and_persist(scpi, dac, src_enabled)),
    ]
    if not allow_dirty:
        checks.append(("REG-06: Clean Firmware Version (no -dirty)", lambda: reg06_no_dirty_version(scpi)))
    for name, fn in checks:
        try:
            ok, detail = fn()
        except Exception as e:
            ok, detail = False, f"EXCEPTION: {e}"
        results.append((name, ok, detail))
    return results


def main():
    cfg = load_bench_config()
    ap = argparse.ArgumentParser(description="ClearSound DAC Regression Test Suite")
    ap.add_argument("--dac", default=cfg["dac_alsa"])
    ap.add_argument("--mic", default=cfg["mic_alsa"])
    ap.add_argument("--midi", default=cfg["midi_dev"])
    ap.add_argument("--allow-dirty", action="store_true", help="Allow -dirty firmware version during dev")
    args = ap.parse_args()

    try:
        with open(stream0_path(cfg)) as f:
            is_800m = "384000" in f.read()
    except OSError:
        is_800m = True

    scpi = ScpiMidi(args.midi)
    try:
        scpi.send("AMP:POWer:TIMeout -1")
        res = run_suite(scpi, args.dac, args.mic, src_enabled=is_800m, allow_dirty=args.allow_dirty)
    finally:
        scpi.send("AMP:POWer:TIMeout -1")
        scpi.close()

    passed = sum(1 for _, ok, _ in res if ok)
    print(f"\n### Regression Test Suite ({passed}/{len(res)} PASSED)\n")
    for name, ok, detail in res:
        print(f"- {'PASS' if ok else 'FAIL'} | {name} | {detail}")
    sys.exit(0 if passed == len(res) else 1)


if __name__ == "__main__":
    main()
