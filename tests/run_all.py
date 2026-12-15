#!/usr/bin/env python3
"""
ClearSound DAC — Unified Release-Gate Qualification Runner
Covers all 5 release-gate areas:
  1. SCPI command, parameter-range, and error-code suite
  2. Bit-Perfect Wire Loopback (DATA DAC0 -> pin 32 ADC1 -> USB mic hw:4,0)
  3. Acoustic Loopback (DAC hw:4,0 -> bench mic plughw:3,0) + saved FFT PNGs
  4. Fault-injection self-tests catching errors in BOTH bit-perfect & acoustic
"""
import argparse
import datetime
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from acoustic import suite as acoustic_suite
from bitperfect import suite as bp_suite
from common.config import load_bench_config, stream0_path
from common.pdf_report import build_pdf_report
from common.scpi import ScpiMidi
import dop_suite
from fgen import suite as fgen_suite
from regression import suite as reg_suite
from scpi import suite as scpi_suite


def detect_800mhz(s0_path=None):
    try:
        with open(s0_path or stream0_path(), "r") as f:
            txt = f.read()
        return "384000" in txt
    except OSError:
        return True


def fmt_cell(res):
    ok, info = res
    return f"{'PASS' if ok else 'FAIL'} ({info})"


def print_table(title, rows):
    print(f"\n### {title}\n")
    print("| `fs` (Hz) | Max Taps | 1: Straight-Through | 2: EQ Only | 3: Upsampler Only | 4: EQ + Upsampler |")
    print("| :---: | :---: | :---: | :---: | :---: | :---: |")
    passed = 0
    total = 0
    for fs, taps, c1, c2, c3, c4 in rows:
        print(f"| {fs:,} | {taps:,} | {fmt_cell(c1)} | {fmt_cell(c2)} | {fmt_cell(c3)} | {fmt_cell(c4)} |")
        for ok, _ in (c1, c2, c3, c4):
            total += 1
            if ok:
                passed += 1
    print(f"\n**Subtotal**: {passed}/{total} PASSED")
    return passed == total


def main():
    cfg = load_bench_config()
    ap = argparse.ArgumentParser()
    ap.add_argument("--dac", default=cfg["dac_alsa"], help="ALSA device for DAC / ADC1 wire loopback")
    ap.add_argument("--mic", default=cfg["mic_alsa"], help="ALSA device for bench acoustic mic")
    ap.add_argument("--midi", default=cfg["midi_dev"], help="Raw MIDI device for SCPI")
    ap.add_argument("--fs", type=int, nargs="*", help="Subset of sample rates")
    ap.add_argument("--only", choices=["scpi", "wire", "acoustic", "dop", "regression", "fgen"], help="Run only one suite")
    ap.add_argument("--no-fault-check", action="store_true", help="Skip trailing fault-injection checks")
    ap.add_argument("--plot-dir", default=None, help="Directory to save acoustic FFT PNGs")
    args = ap.parse_args()

    is_800m = detect_800mhz(stream0_path(cfg))
    clk_label = "800MHz" if is_800m else "600MHz"
    rates = args.fs if args.fs else (None if is_800m else [44100, 48000, 88200, 96000, 176400, 192000])

    if args.plot_dir:
        plot_dir = args.plot_dir
    else:
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        plot_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results", f"{ts}_{clk_label}")

    print(f"Detected build clock: **{clk_label}** (SRC={'enabled' if is_800m else 'disabled'})")

    scpi = ScpiMidi(args.midi)
    all_ok = True
    fw_idn = ""
    scpi_res = None
    bp_rows = None
    ac_rows = None
    dop_res = None
    faults = None
    try:
        fw_idn = scpi.query("*IDN?")
        scpi.send("POWER:TIMEout -1")

        if args.only in (None, "scpi"):
            scpi_res = scpi_suite.run_suite(scpi, src_enabled=is_800m)
            fails = [r for r in scpi_res if not r[1]]
            print(f"\n### Table 0: SCPI Commands, Ranges & Error Codes\n")
            print(f"**Subtotal**: {len(scpi_res) - len(fails)}/{len(scpi_res)} PASSED")
            for name, _, detail in fails:
                print(f"- FAIL {name}: {detail}")
            all_ok &= (len(fails) == 0)

        if args.only in (None, "wire"):
            bp_rows = bp_suite.run_suite(scpi, args.dac, rates=rates, src_enabled=is_800m) if not is_800m else bp_suite.run_suite(scpi, args.dac, rates=rates)
            all_ok &= print_table("Table 1: Bit-Perfect Wire Loopback (ADC1)", bp_rows)

        if args.only in (None, "acoustic"):
            ac_rows = acoustic_suite.run_suite(scpi, args.dac, args.mic, rates=rates, src_enabled=is_800m, plot_dir=plot_dir)
            all_ok &= print_table("Table 2: Acoustic Loopback (Bench Mic)", ac_rows)
            print(f"\nFFT plots saved to: `{plot_dir}`")

        if args.only in (None, "dop"):
            dop_res = dop_suite.run_suite(scpi, args.dac, args.mic, rates=rates or None, plot_dir=plot_dir)
            dop_fails = [r for r in dop_res if not r[1]]
            print(f"\n### Table 2b: DoP64/DoP128 Acoustic & PCM<->DoP Switching\n")
            for name, ok, detail in dop_res:
                print(f"- {'PASS' if ok else 'FAIL'} | {name} | {detail}")
            print(f"\n**Subtotal**: {len(dop_res) - len(dop_fails)}/{len(dop_res)} PASSED")
            all_ok &= (len(dop_fails) == 0)

        if args.only in (None, "regression"):
            reg_res = reg_suite.run_suite(scpi, args.dac, args.mic, src_enabled=is_800m)
            reg_fails = [r for r in reg_res if not r[1]]
            print(f"\n### Table 3: Maintained Regression Suite\n")
            for name, ok, detail in reg_res:
                print(f"- {'PASS' if ok else 'FAIL'} | {name} | {detail}")
            print(f"\n**Subtotal**: {len(reg_res) - len(reg_fails)}/{len(reg_res)} PASSED")
            all_ok &= (len(reg_fails) == 0)

        if args.only in (None, "fgen"):
            fgen_res = fgen_suite.run_suite(scpi, args.dac, max_fs=384000 if is_800m else 192000)
            fgen_fails = [r for r in fgen_res if not r[1]]
            print(f"\n### Table 4: 33220A-Compatible FGEN Suite\n")
            print(f"**Subtotal**: {len(fgen_res) - len(fgen_fails)}/{len(fgen_res)} PASSED")
            all_ok &= (len(fgen_fails) == 0)

        if all_ok and not args.no_fault_check and args.only is None:
            print("\n### Negative / Fault-Injection & Mixer Gain Self-Test\n")
            faults = bp_suite.run_fault_checks(scpi, args.dac, src_enabled=is_800m)
            faults += acoustic_suite.run_fault_checks(scpi, args.dac, args.mic)
            faults += bp_suite.run_mixer_gain_checks(scpi, args.dac)
            for name, ok, status in faults:
                print(f"- {name}: **{status}**")
                all_ok &= ok
        elif not all_ok:
            print("\nSkipping fault-injection self-test because functional cases failed.")

        scpi.send("DIAG:SRC:PHASE 8")
        if is_800m:
            scpi.send("SRC:STATe 1")
    finally:
        scpi.close()

    report_data = dict(
        fw_idn=fw_idn,
        clk_label=clk_label,
        timestamp=datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
        all_ok=all_ok,
        scpi_res=scpi_res,
        bp_rows=bp_rows,
        ac_rows=ac_rows,
        dop_res=dop_res,
        faults=faults,
        plot_dir=plot_dir,
    )
    os.makedirs(plot_dir, exist_ok=True)
    with open(os.path.join(plot_dir, "report_data.json"), "w") as jf:
        json.dump(report_data, jf, indent=2, default=lambda o: o.item() if hasattr(o, "item") else str(o))

    pdf_path = os.path.join(plot_dir, f"ClearSound_Test_Report_{clk_label}.pdf")
    build_pdf_report(pdf_path, **report_data)
    print(f"\nPDF report saved to: `{pdf_path}`")

    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
