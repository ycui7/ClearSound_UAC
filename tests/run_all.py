#!/usr/bin/env python3
"""
ClearSound DAC — Unified Qualification Runner
Runs both:
  Table 1: Bit-Perfect Wire Loopback (DATA DAC0 -> pin 32 ADC1 -> USB mic hw:4,0)
  Table 2: Acoustic Loopback (DAC hw:4,0 -> bench mic plughw:3,0)
Plus 4 trailing negative fault-injection checks after all functional cases PASS.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from acoustic import suite as acoustic_suite
from bitperfect import suite as bp_suite
from common.scpi import ScpiMidi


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
    ap = argparse.ArgumentParser()
    ap.add_argument("--dac", default="hw:4,0", help="ALSA device for DAC / ADC1 wire loopback")
    ap.add_argument("--mic", default="plughw:3,0", help="ALSA device for bench acoustic mic")
    ap.add_argument("--midi", default="/dev/snd/midiC4D0", help="Raw MIDI device for SCPI")
    ap.add_argument("--fs", type=int, nargs="*", help="Subset of sample rates (default: all 8)")
    ap.add_argument("--only", choices=["wire", "acoustic"], help="Run only one suite")
    ap.add_argument("--no-fault-check", action="store_true", help="Skip trailing fault-injection checks")
    args = ap.parse_args()

    scpi = ScpiMidi(args.midi)
    all_ok = True
    try:
        scpi.send("POWER:TIMEout -1")
        if args.only in (None, "wire"):
            bp_rows = bp_suite.run_suite(scpi, args.dac, rates=args.fs)
            all_ok &= print_table("Table 1: Bit-Perfect Wire Loopback (ADC1)", bp_rows)
        if args.only in (None, "acoustic"):
            ac_rows = acoustic_suite.run_suite(scpi, args.dac, args.mic, rates=args.fs)
            all_ok &= print_table("Table 2: Acoustic Loopback (Bench Mic)", ac_rows)

        if all_ok and not args.no_fault_check:
            print("\n### Negative / Fault-Injection Self-Test (all 4 MUST be caught)\n")
            faults = bp_suite.run_fault_checks(scpi, args.dac)
            for name, ok, status in faults:
                print(f"- {name}: **{status}**")
                all_ok &= ok
        elif not all_ok:
            print("\nSkipping fault-injection self-test because functional cases failed.")

        scpi.send("DEBUG:SRC:PHASe AUTO")
        scpi.send("SRC:STATe 1")
    finally:
        scpi.close()

    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
