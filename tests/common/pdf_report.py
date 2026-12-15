"""Generate a multi-page PDF release-gate report with tables and FFT plots."""
import os
from PIL import Image, ImageDraw, ImageFont


def _load_font(size, bold=False):
    candidates = [
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf" if bold else "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    ]
    for p in candidates:
        if os.path.exists(p):
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def _draw_table(dr, x, y, headers, rows, col_widths, font_h, font_r, row_h=28):
    # Header row
    cx = x
    for h, w in zip(headers, col_widths):
        dr.rectangle([cx, y, cx + w, y + row_h], fill=(35, 55, 90), outline=(180, 180, 180))
        dr.text((cx + 6, y + 6), h, fill=(255, 255, 255), font=font_h)
        cx += w
    y += row_h
    # Data rows
    for idx, row in enumerate(rows):
        bg = (248, 250, 253) if idx % 2 == 0 else (255, 255, 255)
        cx = x
        for val, w in zip(row, col_widths):
            cell_bg = bg
            txt_col = (25, 25, 25)
            if isinstance(val, str):
                if val.startswith("PASS") or val == "CAUGHT":
                    txt_col = (15, 120, 45)
                elif val.startswith("FAIL") or val == "MISSED":
                    cell_bg = (255, 232, 232)
                    txt_col = (190, 25, 25)
            dr.rectangle([cx, y, cx + w, y + row_h], fill=cell_bg, outline=(210, 210, 210))
            dr.text((cx + 6, y + 6), str(val), fill=txt_col, font=font_r)
            cx += w
        y += row_h
    return y


def build_section_pages(
    *,
    fw_idn,
    clk_label,
    timestamp,
    all_ok,
    scpi_res,
    bp_rows,
    ac_rows,
    faults,
    plot_dir,
    dop_res=None,
):
    """Build PIL Image pages for one clock rate (summary + SCPI tree + 2x2 FFT grids)."""
    W, H = 1650, 1275  # 11 x 8.5 in @ 150 DPI (landscape)
    f_title = _load_font(30, bold=True)
    f_sub = _load_font(18, bold=False)
    f_sec = _load_font(20, bold=True)
    f_th = _load_font(14, bold=True)
    f_td = _load_font(13, bold=False)

    pages = []

    # ---------------- Page 1: Summary + Table 0 + Table 1 ----------------
    p1 = Image.new("RGB", (W, H), (255, 255, 255))
    dr = ImageDraw.Draw(p1)
    y = 40
    dr.text((50, y), f"ClearSound DAC — Qualification Test Report ({clk_label})", fill=(20, 30, 50), font=f_title)
    badge_col = (20, 140, 60) if all_ok else (200, 30, 30)
    dr.rectangle([W - 210, y, W - 50, y + 40], fill=badge_col)
    dr.text((W - 180, y + 7), "ALL PASS" if all_ok else "FAILED", fill=(255, 255, 255), font=f_sec)
    y += 46
    dr.text((50, y), f"Firmware: {fw_idn}   |   Date: {timestamp}", fill=(70, 70, 70), font=f_sub)
    y += 38

    # SCPI summary
    if scpi_res is not None:
        scpi_pass = sum(1 for _, ok, _ in scpi_res if ok)
        dr.text((50, y), f"1. SCPI Command, Parameter-Range & Error-Code Suite: {scpi_pass}/{len(scpi_res)} PASSED", fill=(20, 30, 50), font=f_sec)
        y += 34

    # Table 1: Bit-Perfect Wire Loopback
    if bp_rows:
        bp_pass = sum(1 for r in bp_rows for ok, _ in r[2:] if ok)
        bp_tot = len(bp_rows) * 4
        dr.text((50, y), f"2. Bit-Perfect Wire Loopback (ADC1): {bp_pass}/{bp_tot} PASSED", fill=(20, 30, 50), font=f_sec)
        y += 30
        headers = ["fs (Hz)", "Max Taps", "1: Straight-Through", "2: EQ Only", "3: Upsampler Only", "4: EQ + Upsampler"]
        widths = [120, 110, 330, 330, 330, 330]
        t_rows = []
        for fs, taps, c1, c2, c3, c4 in bp_rows:
            t_rows.append([
                f"{fs:,}",
                f"{taps:,}",
                f"{'PASS' if c1[0] else 'FAIL'} ({c1[1]})",
                f"{'PASS' if c2[0] else 'FAIL'} ({c2[1]})",
                f"{'PASS' if c3[0] else 'FAIL'} ({c3[1]})",
                f"{'PASS' if c4[0] else 'FAIL'} ({c4[1]})",
            ])
        y = _draw_table(dr, 50, y, headers, t_rows, widths, f_th, f_td, row_h=28)
        y += 28

    # Table 2: Acoustic Loopback
    if ac_rows:
        ac_pass = sum(1 for r in ac_rows for ok, _ in r[2:] if ok)
        ac_tot = len(ac_rows) * 4
        dr.text((50, y), f"3. Acoustic Loopback (Bench Mic): {ac_pass}/{ac_tot} PASSED", fill=(20, 30, 50), font=f_sec)
        y += 30
        headers = ["fs (Hz)", "Max Taps", "1: Straight-Through", "2: EQ Only", "3: Upsampler Only", "4: EQ + Upsampler"]
        widths = [120, 110, 330, 330, 330, 330]
        t_rows = []
        for fs, taps, c1, c2, c3, c4 in ac_rows:
            t_rows.append([
                f"{fs:,}",
                f"{taps:,}",
                f"{'PASS' if c1[0] else 'FAIL'} ({c1[1]})",
                f"{'PASS' if c2[0] else 'FAIL'} ({c2[1]})",
                f"{'PASS' if c3[0] else 'FAIL'} ({c3[1]})",
                f"{'PASS' if c4[0] else 'FAIL'} ({c4[1]})",
            ])
        y = _draw_table(dr, 50, y, headers, t_rows, widths, f_th, f_td, row_h=28)
        y += 24

    # Fault-injection self-test
    if faults:
        f_pass = sum(1 for _, ok, _ in faults if ok)
        dr.text((50, y), f"4. Fault-Injection Self-Test (Error Catching): {f_pass}/{len(faults)} CAUGHT", fill=(20, 30, 50), font=f_sec)
        y += 30
        f_rows = [[name, status] for name, _, status in faults]
        _draw_table(dr, 50, y, ["Injected Fault", "Result"], f_rows, [650, 350], f_th, f_td, row_h=26)

    pages.append(p1)

    # ---------------- DoP Qualification Page ----------------
    if dop_res:
        pd = Image.new("RGB", (W, H), (255, 255, 255))
        dd = ImageDraw.Draw(pd)
        dop_pass = sum(1 for _, ok, _ in dop_res if ok)
        dd.text((50, 36), "ClearSound DAC — DoP64/DoP128 Acoustic & PCM<->DoP Switching", fill=(20, 30, 50), font=f_title)
        dd.text((50, 86), f"Firmware: {fw_idn}   |   {dop_pass}/{len(dop_res)} PASSED", fill=(70, 70, 70), font=f_sub)
        d_rows = []
        for name, ok, detail in dop_res:
            d_rows.append([name, "PASS" if ok else "FAIL", detail])
        _draw_table(dd, 50, 130, ["Test", "Result", "Detail"], d_rows,
                    [430, 100, 1000], f_th, f_td, row_h=29)
        pages.append(pd)

    # ---------------- SCPI Tree-Structured Command Result Pages ----------------
    if scpi_res:
        # Group SCPI results by subsystem tree prefix (e.g. SYST, DAC:MUTe, DAC:THD, SRC, EQ, ...)
        groups = []
        group_map = {}
        for name, ok, detail in scpi_res:
            cmd = detail.split(" -> ", 1)[0].strip()
            parts = cmd.split(":")
            if cmd.startswith("*"):
                grp = "IEEE 488.2 (*)"
            elif len(parts) >= 2 and parts[0].upper() in ("DAC", "DIAG", "AMP", "MIX"):
                grp = f"{parts[0]}:{parts[1].rstrip('?')}"
            elif parts[0].upper() in ("FOO",):
                grp = "Error Handling (Unknown Header)"
            else:
                grp = parts[0].rstrip("?")
            if grp not in group_map:
                group_map[grp] = []
                groups.append((grp, group_map[grp]))
            group_map[grp].append((name, ok, detail))

        # Flatten into renderable rows: ("GROUP", title) or ("ROW", cmd, resp, expect, status)
        flat = []
        for grp, items in groups:
            g_pass = sum(1 for _, ok, _ in items if ok)
            flat.append(("GROUP", f"{grp}  ({g_pass}/{len(items)} PASS)"))
            for name, ok, detail in items:
                if " -> " in detail:
                    cmd_s, rest = detail.split(" -> ", 1)
                else:
                    cmd_s, rest = name, detail
                if " (expected " in rest and rest.endswith(")"):
                    resp_s, exp_part = rest.rsplit(" (expected ", 1)
                    exp_s = exp_part[:-1]
                else:
                    resp_s = rest
                    exp_s = name
                if len(resp_s) > 62:
                    resp_s = resp_s[:59] + "..."
                if len(exp_s) > 58:
                    exp_s = exp_s[:55] + "..."
                flat.append(("ROW", cmd_s.strip(), resp_s.strip(), exp_s.strip(), "PASS" if ok else "FAIL"))

        # Paginate across landscape pages
        row_h = 24
        max_y = H - 50
        scpi_page_num = 0
        idx = 0
        while idx < len(flat):
            scpi_page_num += 1
            pg = Image.new("RGB", (W, H), (255, 255, 255))
            pdr = ImageDraw.Draw(pg)
            pdr.text(
                (50, 32),
                f"SCPI Command Tree Results — Page {scpi_page_num} ({clk_label})",
                fill=(20, 30, 50),
                font=f_title,
            )
            cy = 82
            # Column header
            col_w = [340, 580, 520, 110]
            headers = ["Command Issued", "Response / SYSTem:ERRor?", "Expectation", "Result"]
            cx = 50
            for h, w in zip(headers, col_w):
                pdr.rectangle([cx, cy, cx + w, cy + 26], fill=(35, 55, 90), outline=(180, 180, 180))
                pdr.text((cx + 6, cy + 5), h, fill=(255, 255, 255), font=f_th)
                cx += w
            cy += 26

            while idx < len(flat) and cy + row_h <= max_y:
                item = flat[idx]
                if item[0] == "GROUP":
                    pdr.rectangle([50, cy, 50 + sum(col_w), cy + row_h], fill=(228, 236, 248), outline=(190, 200, 220))
                    pdr.text((58, cy + 4), item[1], fill=(20, 40, 80), font=f_th)
                    cy += row_h
                else:
                    _, cmd_s, resp_s, exp_s, st_s = item
                    bg = (255, 255, 255) if (idx % 2 == 0) else (248, 250, 253)
                    cx = 50
                    for col_i, (val, w) in enumerate(zip([f"  ├─ {cmd_s}", resp_s, exp_s, st_s], col_w)):
                        cbg = bg
                        tcol = (25, 25, 25)
                        if col_i == 3:
                            if val == "PASS":
                                tcol = (15, 120, 45)
                            else:
                                cbg = (255, 232, 232)
                                tcol = (190, 25, 25)
                        pdr.rectangle([cx, cy, cx + w, cy + row_h], fill=cbg, outline=(220, 220, 220))
                        pdr.text((cx + 6, cy + 4), val, fill=tcol, font=f_td)
                        cx += w
                    cy += row_h
                idx += 1
            pages.append(pg)

    # ---------------- Pages 2..N: 2x2 Acoustic FFT Plot Grids per fs ----------------
    if ac_rows and plot_dir and os.path.isdir(plot_dir):
        mode_tags = ["1_st", "2_eq", "3_src", "4_eq_src"]
        for fs, taps, *_ in ac_rows:
            pngs = [os.path.join(plot_dir, f"fft_{fs}_{m}.png") for m in mode_tags]
            existing = [p for p in pngs if os.path.exists(p)]
            if not existing:
                continue
            pg = Image.new("RGB", (W, H), (255, 255, 255))
            pdr = ImageDraw.Draw(pg)
            pdr.text((50, 32), f"Acoustic Loopback FFT Plots — fs = {fs:,} Hz (Max Taps = {taps:,}, {clk_label})", fill=(20, 30, 50), font=f_title)
            coords = [(50, 95), (840, 95), (50, 670), (840, 670)]
            for idx, pth in enumerate(pngs):
                if os.path.exists(pth):
                    im = Image.open(pth).convert("RGB").resize((760, 520), Image.Resampling.LANCZOS)
                    pg.paste(im, coords[idx])
            pages.append(pg)

    return pages


def build_persistence_page():
    """Build a dedicated Letter-landscape page documenting QSPI flash persistence data & firmware defaults."""
    W, H = 1650, 1275
    f_title = _load_font(34, bold=True)
    f_h2 = _load_font(22, bold=True)
    f_sub = _load_font(17)
    f_th = _load_font(16, bold=True)
    f_td = _load_font(15)

    pg = Image.new("RGB", (W, H), (255, 255, 255))
    dr = ImageDraw.Draw(pg)

    dr.text((50, 36), "ClearSound DAC — Persistence Data & Firmware Defaults", fill=(20, 30, 50), font=f_title)
    dr.text(
        (50, 84),
        "Storage: QSPI Flash Data Partition  |  Format: 32-byte append-only journal (trim_slot_t, v3, 128 slots / 4 KiB sector)",
        fill=(70, 80, 95),
        font=f_sub,
    )
    dr.line([(50, 118), (W - 50, 118)], fill=(200, 210, 225), width=2)

    y = 140
    dr.text((50, y), "Table P1: Persisted Settings (QSPI Flash Journal — csd_trim_store.c)", fill=(20, 30, 50), font=f_h2)
    y += 36
    p_headers = ["Field", "Type / Encoding", "SCPI Command", "Valid Range", "Firmware Default", "Notes"]
    p_widths = [180, 200, 250, 230, 190, 500]
    p_rows = [
        ["trim_l_88", "int32 (Q8.8 dB)", "VOLume:TRIM:LEFT", "0.00 to -32.00 dB", "0.00 dB (0)", "Left channel DAC calibration trim"],
        ["trim_r_88", "int32 (Q8.8 dB)", "VOLume:TRIM:RIGHt", "0.00 to -32.00 dB", "0.00 dB (0)", "Right channel DAC calibration trim"],
        ["pw_timeout_s", "int32 (seconds)", "AMP:POWer:TIMeout", "-1 (never), 1..86400 s", "300 s (5 min)", "0 is transient only (never journalled)"],
        ["opt_bits[0]", "uint32 (bit 0, v3+)", "SRC:STATe", "0 (OFF) or 1 (ON)", "0 (OFF)", "8x XMOS SRC + ES9219Q FIR bypass (800MHz only)"],
        ["magic", "uint32", "— (internal)", "0x43535254 ('TRSC')", "0x43535254", "Prevents confusion with XE/XEF boot blocks"],
        ["version_len", "uint32", "— (internal)", "v3 << 16 | 3", "0x00030003", "Older v1 records rejected -> defaults adopted"],
        ["seq", "uint32", "— (internal)", "Monotone 1..2^32-1", "0 (unwritten)", "Newest valid sequence number wins on boot"],
        ["chk", "uint32", "— (internal)", "Word-sum checksum", "Computed", "Covers words 0..5 + opt_bits (word 7) for v3"],
    ]
    y = _draw_table(dr, 50, y, p_headers, p_rows, p_widths, f_th, f_td, row_h=34)

    y += 40
    dr.text((50, y), "Table P2: Non-Persisted Runtime Settings (Reset to Firmware Default on Every Boot)", fill=(20, 30, 50), font=f_h2)
    y += 36
    np_headers = ["Subsystem", "SCPI / USB Control", "Firmware Boot Default", "Behavior"]
    np_widths = [240, 320, 260, 730]
    np_rows = [
        ["FIR / Biquad EQ", "EQ:STATe / EQ:KERnel", "OFF (identity kernel)", "Host reloads custom EQ kernel per session"],
        ["USB Mixer Gain", "MIX:GAIN:USB", "0.00 dB (32768)", "Unity gain (bit-perfect) until adjusted by host"],
        ["USB Host Volume / Mute", "UAC2 Master & Speaker", "0.00 dB / Unmuted", "Managed by host OS audio stack on enumeration"],
        ["Diagnostic Generator", "GENerator:STATe", "OFF", "Never left active across power cycles"],
        ["I2S Wire Loopback", "DIAG:I2S:LOOPback", "OFF (0)", "Bench qualification aid; disabled at boot"],
    ]
    _draw_table(dr, 50, y, np_headers, np_rows, np_widths, f_th, f_td, row_h=34)

    return pg


def build_pdf_report(out_pdf, **kwargs):
    """Build a multi-page Letter-landscape PDF for a single clock rate."""
    pages = build_section_pages(**kwargs)
    pages.append(build_persistence_page())
    os.makedirs(os.path.dirname(out_pdf), exist_ok=True)
    pages[0].save(out_pdf, "PDF", resolution=150.0, save_all=True, append_images=pages[1:])
    return out_pdf


def build_combined_pdf_report(out_pdf, sections):
    """Build one combined multi-page PDF from multiple clock-rate section dicts (e.g. 600MHz + 800MHz)."""
    all_pages = []
    for sec in sections:
        all_pages.extend(build_section_pages(**sec))
    all_pages.append(build_persistence_page())
    os.makedirs(os.path.dirname(out_pdf), exist_ok=True)
    all_pages[0].save(out_pdf, "PDF", resolution=150.0, save_all=True, append_images=all_pages[1:])
    return out_pdf
