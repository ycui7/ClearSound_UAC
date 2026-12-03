#!/usr/bin/env python3
"""Combine 600MHz and 800MHz test result directories into one unified release PDF."""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common.pdf_report import build_combined_pdf_report


def main():
    if len(sys.argv) < 4:
        print("Usage: combine_release_pdf.py <out.pdf> <dir_600M> <dir_800M> [...]")
        sys.exit(2)
    out_pdf = sys.argv[1]
    sections = []
    for d in sys.argv[2:]:
        with open(os.path.join(d, "report_data.json"), "r") as f:
            sections.append(json.load(f))
    build_combined_pdf_report(out_pdf, sections)
    print(f"Combined dual-clock release PDF saved to: {out_pdf}")


if __name__ == "__main__":
    main()
