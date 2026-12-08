"""Comprehensive SCPI v2 command, parameter-range, and error-code test suite."""


def _clear_err(scpi):
    for _ in range(16):
        r = scpi.query("SYSTem:ERRor?")
        if r.startswith("0,"):
            return


def _check_cmd(scpi, cmd, expect_err_prefix="0,"):
    _clear_err(scpi)
    scpi.send(cmd)
    err = scpi.query("SYSTem:ERRor?")
    ok = err.startswith(expect_err_prefix)
    return ok, f"{cmd} -> {err} (expected {expect_err_prefix}*)"


def _check_query(scpi, cmd, validator=None, expect_err_prefix="0,"):
    _clear_err(scpi)
    rep = scpi.query(cmd)
    err = scpi.query("SYSTem:ERRor?")
    err_ok = err.startswith(expect_err_prefix)
    try:
        val_ok = True if validator is None else bool(validator(rep))
    except Exception:
        val_ok = False
    ok = err_ok and val_ok
    return ok, f"{cmd} -> '{rep}' | err={err}"


def run_suite(scpi, src_enabled=True):
    """Run all SCPI v2 command, range, and error-code checks.

    Returns list of (name, passed, detail).
    """
    results = []

    def rec(name, res):
        results.append((name, res[0], res[1]))

    try:
        # 1. IEEE 488.2 & System
        rec("IDN", _check_query(scpi, "*IDN?", lambda r: "ClearSound" in r or len(r) > 5))
        rec("IDN clean (no dirty)", _check_query(scpi, "*IDN?", lambda r: "dirty" not in r.lower()))
        rec("SYST:FIRM?", _check_query(scpi, "SYStem:FIRMware?", lambda r: len(r) > 5))
        rec("SYST:FIRM? clean (no dirty)", _check_query(scpi, "SYStem:FIRMware?", lambda r: "dirty" not in r.lower()))
        rec("SYST:PERS?", _check_query(scpi, "SYStem:PERSist?", lambda r: len(r) > 0))
        rec("Unknown cmd -> -113", _check_cmd(scpi, "FOO:BAR:BAZ?", "-113,"))

        # 2. DAC Mute (returns "<muted>,<err>")
        rec("DAC:MUTe 1", _check_cmd(scpi, "DAC:MUTe 1", "0,"))
        rec("DAC:MUTe? == 1,0", _check_query(scpi, "DAC:MUTe?", lambda r: r.strip().startswith("1,")))
        rec("DAC:MUTe:TOGgle", _check_cmd(scpi, "DAC:MUTe:TOGgle", "0,"))
        rec("DAC:MUTe? == 0,0", _check_query(scpi, "DAC:MUTe?", lambda r: r.strip().startswith("0,")))
        rec("DAC:MUTe invalid (2)", _check_cmd(scpi, "DAC:MUTe 2", "-"))

        # 3. DAC Filter
        rec("DAC:FILTer HYB", _check_cmd(scpi, "DAC:FILTer HYB", "0,"))
        rec("DAC:FILTer? == HYBRID", _check_query(scpi, "DAC:FILTer?", lambda r: "HYB" in r.upper()))
        rec("DAC:FILTer LIN", _check_cmd(scpi, "DAC:FILTer LIN", "0,"))
        rec("DAC:FILTer? == LINEAR", _check_query(scpi, "DAC:FILTer?", lambda r: "LIN" in r.upper()))
        rec("DAC:FILTer invalid", _check_cmd(scpi, "DAC:FILTer BOGUS", "-"))
        rec("DAC:CLocK?", _check_query(scpi, "DAC:CLocK?", lambda r: len(r) > 0))

        # 4. DAC THD & Crosstalk
        rec("DAC:THD:STATe 0", _check_cmd(scpi, "DAC:THD:STATe 0", "0,"))
        rec("DAC:THD:STATe?", _check_query(scpi, "DAC:THD:STATe?", lambda r: r.strip().startswith(("0,", "1,"))))
        rec("DAC:THD:C2 0,0", _check_cmd(scpi, "DAC:THD:C2 0,0", "0,"))
        rec("DAC:THD:C2 missing param -> -109", _check_cmd(scpi, "DAC:THD:C2 0", "-109,"))
        rec("DAC:THD:C2?", _check_query(scpi, "DAC:THD:C2?", lambda r: len(r) > 0))
        rec("DAC:THD:C2 out-of-range", _check_cmd(scpi, "DAC:THD:C2 99999,0", "-"))
        rec("DAC:THD:C3 0,0", _check_cmd(scpi, "DAC:THD:C3 0,0", "0,"))
        rec("DAC:THD:C3 missing param -> -109", _check_cmd(scpi, "DAC:THD:C3 0", "-109,"))
        rec("DAC:THD:C3?", _check_query(scpi, "DAC:THD:C3?", lambda r: len(r) > 0))
        rec("DAC:THD:C3 out-of-range", _check_cmd(scpi, "DAC:THD:C3 99999,0", "-"))
        rec("DAC:XTALk:STATe 0", _check_cmd(scpi, "DAC:XTALk:STATe 0", "0,"))
        rec("DAC:XTALk:STATe?", _check_query(scpi, "DAC:XTALk:STATe?", lambda r: r.strip().startswith(("0,", "1,"))))
        rec("DAC:XTALk:SCALe?", _check_query(scpi, "DAC:XTALk:SCALe?", lambda r: len(r) > 0))
        rec("DAC:XTALk:SCALe out-of-range", _check_cmd(scpi, "DAC:XTALk:SCALe 99999", "-"))

        # 5. DAC Volume & Offset
        rec("DAC:VOL:LEVel?", _check_query(scpi, "DAC:VOLume:LEVel?", lambda r: len(r) > 0))
        rec("DAC:VOL:STATus?", _check_query(scpi, "DAC:VOLume:STATus?", lambda r: len(r) > 0))
        rec("DAC:VOL:OFFSet?", _check_query(scpi, "DAC:VOLume:OFFSet?", lambda r: "," in r))
        rec("DAC:VOL:LEVel out-of-range", _check_cmd(scpi, "DAC:VOLume:LEVel 500", "-"))

        # 6. ADC placeholder
        rec("ADC:STATe? == 0,0", _check_query(scpi, "ADC:STATe?", lambda r: r.strip() == "0,0"))

        # 7. SRC (clock-aware: 600MHz rejects SRC:STATe 1 with -221)
        rec("SRC:STATe 0", _check_cmd(scpi, "SRC:STATe 0", "0,"))
        if src_enabled:
            rec("SRC:STATe 1 (800M)", _check_cmd(scpi, "SRC:STATe 1", "0,"))
        else:
            rec("SRC:STATe 1 rejected (600M)", _check_cmd(scpi, "SRC:STATe 1", "-221,"))
        rec("SRC:STATe invalid (2)", _check_cmd(scpi, "SRC:STATe 2", "-"))
        rec("SRC:STATe?", _check_query(scpi, "SRC:STATe?", lambda r: "," in r))
        rec("SRC:RATio?", _check_query(scpi, "SRC:RATio?", lambda r: len(r) > 0))
        rec("SRC:WIRERate?", _check_query(scpi, "SRC:WIRERate?", lambda r: len(r) > 0))
        rec("SRC:LATency?", _check_query(scpi, "SRC:LATency?", lambda r: len(r) > 0))
        rec("SRC:KERnel:FORMat?", _check_query(scpi, "SRC:KERnel:FORMat?", lambda r: len(r) > 0))

        # 8. EQ
        rec("EQ:STATe 0", _check_cmd(scpi, "EQ:STATe 0", "0,"))
        rec("EQ:STATe 1", _check_cmd(scpi, "EQ:STATe 1", "0,"))
        rec("EQ:STATe invalid (2)", _check_cmd(scpi, "EQ:STATe 2", "-"))
        rec("EQ:STATe?", _check_query(scpi, "EQ:STATe?", lambda r: len(r) > 0))
        rec("EQ:LENgth?", _check_query(scpi, "EQ:LENgth?", lambda r: len(r) > 0))
        rec("EQ:DELay?", _check_query(scpi, "EQ:DELay?", lambda r: len(r) > 0))
        rec("EQ:KERnel:MAX? 48000 == 4096", _check_query(scpi, "EQ:KERnel:MAX? 48000", lambda r: "fir_taps=4096" in r))
        rec("EQ:KERnel:MAX? 96000 == 4096", _check_query(scpi, "EQ:KERnel:MAX? 96000", lambda r: "fir_taps=4096" in r))
        rec("EQ:KERnel:MAX? 192000 == 1792", _check_query(scpi, "EQ:KERnel:MAX? 192000", lambda r: "fir_taps=1792" in r))
        rec("EQ:KERnel:MAX? 384000 == 192", _check_query(scpi, "EQ:KERnel:MAX? 384000", lambda r: "fir_taps=192" in r))
        # Equalizer APO on-device FIR generator
        rec("EQ:FILTer:APPLy invalid fs -> -224", _check_err(scpi, "EQ:FILTer:APPLy 12345", "-224,"))
        rec("EQ:FILTer:CLEar", _check_err(scpi, "EQ:FILTer:CLEar", "0,"))
        rec("EQ:FILTer:ADD Preamp", _check_err(scpi, 'EQ:FILTer:ADD "Preamp: -3.5 dB"', "0,"))
        rec("EQ:FILTer:ADD PK", _check_err(scpi, 'EQ:FILTer:ADD "Filter 1: ON PK Fc 1000 Hz Gain -6.0 dB Q 2.0"', "0,"))
        rec("EQ:FILTer:APPLy 48000", _check_err(scpi, "EQ:FILTer:APPLy 48000", "0,"))
        scpi.send("EQ:KERnel:DEFault")
        rec("EQ:KERnel:FORMat?", _check_query(scpi, "EQ:KERnel:FORMat?", lambda r: len(r) > 0))
        rec("EQ:KERnel:DEFault", _check_cmd(scpi, "EQ:KERnel:DEFault", "0,"))

        # 9. DIAG I2S Loopback
        rec("DIAG:I2S:LOOPback 1", _check_cmd(scpi, "DIAG:I2S:LOOPback 1", "0,"))
        rec("DIAG:I2S:LOOPback? == 1", _check_query(scpi, "DIAG:I2S:LOOPback?", lambda r: r.strip() == "1"))
        rec("DIAG:I2S:LOOPback 0", _check_cmd(scpi, "DIAG:I2S:LOOPback 0", "0,"))
        rec("DIAG:I2S:LOOPback? == 0", _check_query(scpi, "DIAG:I2S:LOOPback?", lambda r: r.strip() == "0"))
        rec("DIAG:I2S:LOOPback invalid (2)", _check_cmd(scpi, "DIAG:I2S:LOOPback 2", "-224,"))

        # 10. MIX, AMP, FGEN
        rec("MIX:GAIN:USB?", _check_query(scpi, "MIX:GAIN:USB?", lambda r: "," in r))
        rec("MIX:GAIN:FGEN?", _check_query(scpi, "MIX:GAIN:FGEN?", lambda r: "," in r))
        rec("MIX:GAIN?", _check_query(scpi, "MIX:GAIN?", lambda r: len(r) > 0))
        rec("AMP:POWer:STATe?", _check_query(scpi, "AMP:POWer:STATe?", lambda r: r.strip() in ("ACTIVE", "IDLE")))
        rec("AMP:POWer:TIMeout -1", _check_cmd(scpi, "AMP:POWer:TIMeout -1", "0,"))
        rec("AMP:POWer:TIMeout?", _check_query(scpi, "AMP:POWer:TIMeout?", lambda r: len(r) > 0))
        rec("AMP:POWer:SAVe?", _check_query(scpi, "AMP:POWer:SAVe?", lambda r: r.strip().startswith(("0,", "1,"))))
        rec("FGEN:STATe?", _check_query(scpi, "FGEN:STATe?", lambda r: len(r) > 0))
        rec("FGEN:OFF", _check_cmd(scpi, "FGEN:OFF", "0,"))
    finally:
        # Restore safe defaults
        scpi.send("DAC:MUTe 0")
        scpi.send("EQ:STATe 0")
        scpi.send("DIAG:I2S:LOOPback 0")
        scpi.send("FGEN:OFF")
        scpi.send("AMP:POWer:TIMeout -1")
        _clear_err(scpi)

    return results
