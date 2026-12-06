/* Agilent / Keysight 33220A-compatible SCPI FGEN interface (Phase 1).
 *
 * Supports:
 *   OUTPut[:STATe] {ON|OFF|1|0}, OUTPut:POLarity {NORMal|INVerted}
 *   FUNCtion[:SHAPe] {SINusoid|SQUare|RAMP|PULSe|NOISe|DC}
 *   FUNCtion:SQUare:DCYCle <pct>
 *   FUNCtion:RAMP:SYMMetry <pct>
 *   FREQuency <hz>
 *   VOLTage <amp>, VOLTage:OFFSet <off>, VOLTage:HIGH <v>, VOLTage:LOW <v>,
 *   VOLTage:UNIT {VPP|VRMS|DBM}
 *   PHASe <deg>
 *   PULSe:DCYCle <pct>, PULSe:WIDTh <sec>, PULSe:PERiod <sec>
 *   APPLy:{SINusoid|SQUare|RAMP|PULSe|NOISe|DC} [<freq>[,<amp>[,<offset>]]]
 *   APPLy?
 *
 * Full-scale calibration: ES9219Q 0 dBFS = 2.0 Vrms = 5.656854 Vpp (2.828427 Vpk).
 * Software-trigger only: hardware-BNC commands (OUTPut:LOAD, OUTPut:SYNC,
 * TRIGger:SOURce EXTernal) return SCPI_ERROR_ILLEGAL_PARAMETER_VALUE (-224).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "scpi/scpi.h"
#include "csd_gen.h"

#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif

extern unsigned csd_gen_live_fs(void);

#define CSD_33220A_VPK_FS  2.8284271247461903   /* 2.0 Vrms * sqrt(2) */
#define CSD_33220A_VPP_FS  5.6568542494923806   /* 2 * Vpk */
#define CSD_33220A_VRMS_FS 2.0

typedef enum {
    UNIT_VPP  = 0,
    UNIT_VRMS = 1,
    UNIT_DBM  = 2
} fg_unit_t;

static unsigned  s_out_on    = 0u;
static unsigned  s_polarity  = 0u;      /* 0=NORM, 1=INV */
static unsigned  s_shape     = CSD_GEN_MODE_SINE;
static double    s_freq_hz   = 1000.0;
static double    s_vpp       = 2.8284271247461903; /* -6 dBFS default */
static double    s_offset_v  = 0.0;
static fg_unit_t s_unit      = UNIT_VPP;
static double    s_phase_deg = 0.0;
static double    s_sq_dcyc   = 50.0;    /* % */
static double    s_ramp_sym  = 50.0;    /* % */
static double    s_puls_dcyc = 50.0;    /* % */

/* Phase 2: Sweep, Burst, Software Trigger (*TRG) */
static unsigned  s_sweep_en     = 0u;
static unsigned  s_sweep_domain = CSD_GEN_DOMAIN_LIN;
static double    s_sweep_time_s = 1.0;
static double    s_freq_start   = 100.0;
static double    s_freq_stop    = 1000.0;
static unsigned  s_burst_en     = 0u;
static unsigned  s_burst_ncyc   = 5u;
static double    s_burst_per_s  = 0.05; /* 50 ms */
static unsigned  s_trig_bus     = 0u;   /* 0=IMM, 1=BUS */

/* Phase 3: Internal modulation (AM, FM, PM, FSK, PWM) */
static unsigned  s_mod_type     = CSD_GEN_MOD_OFF;
static double    s_am_depth     = 100.0;  /* % */
static double    s_am_freq      = 100.0;  /* Hz */
static double    s_fm_dev       = 100.0;  /* Hz */
static double    s_fm_freq      = 10.0;   /* Hz */
static double    s_pm_dev       = 90.0;   /* deg */
static double    s_pm_freq      = 10.0;   /* Hz */
static double    s_fsk_freq     = 2000.0; /* Hz hop */
static double    s_fsk_rate     = 10.0;   /* Hz */
static double    s_pwm_dev      = 10.0;   /* % */
static double    s_pwm_freq     = 10.0;   /* Hz */

static unsigned active_fs(void)
{
    unsigned fs = csd_gen_live_fs();
    return fs ? fs : 48000u;
}

static uint32_t vpp_to_q31(double vpp)
{
    double norm = vpp / CSD_33220A_VPP_FS;
    if (norm <= 0.0) return 1u;
    if (norm >= 1.0) return 0x7FFFFFFFu;
    return (uint32_t)(norm * 2147483647.0);
}

static int32_t volts_to_q31(double v)
{
    double norm = v / CSD_33220A_VPK_FS;
    if (norm >= 1.0)  return 2147483647;
    if (norm <= -1.0) return -2147483647;
    return (int32_t)(norm * 2147483647.0);
}

static double unit_to_vpp(double val, fg_unit_t u)
{
    if (u == UNIT_VRMS) return val * 2.8284271247461903;
    if (u == UNIT_DBM)  return 2.8284271247461903 * sqrt(0.001 * 50.0 * pow(10.0, val / 10.0));
    return val;
}

static double vpp_to_unit(double vpp, fg_unit_t u)
{
    if (u == UNIT_VRMS) return vpp / 2.8284271247461903;
    if (u == UNIT_DBM) {
        double vrms = vpp / 2.8284271247461903;
        if (vrms <= 1e-9) return -180.0;
        return 10.0 * log10((vrms * vrms) / (50.0 * 0.001));
    }
    return vpp;
}

static int fg_apply(void)
{
    if (!s_out_on) {
        csd_gen_request_off();
        return 0;
    }
    unsigned fs = active_fs();
    double nyq = (double)fs * 0.5;
    unsigned run_mode = s_sweep_en ? CSD_GEN_MODE_SWEEP : s_shape;
    if (run_mode == CSD_GEN_MODE_SWEEP) {
        if (s_freq_start < 1.0 || s_freq_start > nyq || s_freq_stop < 1.0 || s_freq_stop > nyq)
            return -1;
    } else if (run_mode != CSD_GEN_MODE_DC && run_mode != CSD_GEN_MODE_NOISE) {
        if (s_freq_hz < 1.0 || s_freq_hz > nyq) return -1;
    }
    unsigned duty_pm = (run_mode == CSD_GEN_MODE_PULSE)
                     ? (unsigned)(s_puls_dcyc * 10.0 + 0.5)
                     : (unsigned)(s_sq_dcyc * 10.0 + 0.5);
    unsigned sym_pm  = (unsigned)(s_ramp_sym * 10.0 + 0.5);
    double ph_norm = fmod(s_phase_deg, 360.0);
    if (ph_norm < 0.0) ph_norm += 360.0;
    uint32_t ph_u32 = (uint32_t)((ph_norm / 360.0) * 4294967296.0);

    int32_t off_q31 = volts_to_q31(s_offset_v);
    uint32_t amp_q31 = vpp_to_q31(s_vpp);
    unsigned f_a_q8, f_b_q8, per_ms = 0u, dom = CSD_GEN_DOMAIN_LIN;
    if (run_mode == CSD_GEN_MODE_SWEEP) {
        f_a_q8 = (unsigned)(s_freq_start * (double)CSD_GEN_HZ_SCALE + 0.5);
        f_b_q8 = (unsigned)(s_freq_stop  * (double)CSD_GEN_HZ_SCALE + 0.5);
        per_ms = (unsigned)(s_sweep_time_s * 1000.0 + 0.5);
        if (per_ms == 0u) per_ms = 1u;
        dom = s_sweep_domain;
    } else if (run_mode == CSD_GEN_MODE_DC || run_mode == CSD_GEN_MODE_NOISE) {
        f_a_q8 = f_b_q8 = CSD_GEN_HZ_SCALE;
    } else {
        f_a_q8 = f_b_q8 = (unsigned)(s_freq_hz * (double)CSD_GEN_HZ_SCALE + 0.5);
    }

    if (run_mode == CSD_GEN_MODE_DC) {
        csd_gen_set_ext(off_q31, 500u, 500u, s_polarity, 0u);
        amp_q31 = 1u;
    } else {
        csd_gen_set_ext(off_q31, duty_pm, sym_pm, s_polarity, ph_u32);
    }

    unsigned bperf = (unsigned)(s_burst_per_s * (double)fs + 0.5);
    csd_gen_set_burst(s_burst_en, s_burst_ncyc, bperf, s_trig_bus);

    /* Phase 3: push modulation params */
    unsigned mfq8 = CSD_GEN_HZ_SCALE, mparam = 0u;
    if (s_mod_type == CSD_GEN_MOD_AM) {
        mfq8   = (unsigned)(s_am_freq * (double)CSD_GEN_HZ_SCALE + 0.5);
        mparam = (uint32_t)((s_am_depth / 100.0) * 2147483647.0);
    } else if (s_mod_type == CSD_GEN_MOD_FM) {
        mfq8   = (unsigned)(s_fm_freq * (double)CSD_GEN_HZ_SCALE + 0.5);
        mparam = (unsigned)(s_fm_dev  * (double)CSD_GEN_HZ_SCALE + 0.5);
    } else if (s_mod_type == CSD_GEN_MOD_PM) {
        mfq8   = (unsigned)(s_pm_freq * (double)CSD_GEN_HZ_SCALE + 0.5);
        mparam = (uint32_t)((s_pm_dev / 360.0) * 4294967296.0);
    } else if (s_mod_type == CSD_GEN_MOD_FSK) {
        mfq8   = (unsigned)(s_fsk_rate * (double)CSD_GEN_HZ_SCALE + 0.5);
        mparam = (unsigned)(s_fsk_freq * (double)CSD_GEN_HZ_SCALE + 0.5);
    } else if (s_mod_type == CSD_GEN_MOD_PWM) {
        mfq8   = (unsigned)(s_pwm_freq * (double)CSD_GEN_HZ_SCALE + 0.5);
        mparam = (unsigned)(s_pwm_dev  * 10.0 + 0.5);
    }
    csd_gen_set_mod(s_mod_type, mfq8, mparam);

    int why = 0;
    return csd_gen_request_arm(run_mode, fs, f_a_q8, f_b_q8, dom,
                               amp_q31, per_ms, &why);
}

static int fg_out_str(scpi_t *c, const char *s)
{
    SCPI_ResultCharacters(c, s, strlen(s));
    return SCPI_RES_OK;
}

static const char *shape_name(unsigned m)
{
    switch (m) {
    case CSD_GEN_MODE_SINE:   return "SIN";
    case CSD_GEN_MODE_SQUARE: return "SQU";
    case CSD_GEN_MODE_RAMP:   return "RAMP";
    case CSD_GEN_MODE_PULSE:  return "PULS";
    case CSD_GEN_MODE_NOISE:  return "NOIS";
    case CSD_GEN_MODE_DC:     return "DC";
    case CSD_GEN_MODE_USER:   return "USER";
    default:                  return "SIN";
    }
}

/* ---- OUTPut ---- */
int csd_33220a_out_set(scpi_t *c)
{
    scpi_bool_t on = FALSE;
    if (!SCPI_ParamBool(c, &on, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    s_out_on = on ? 1u : 0u;
    if (fg_apply() != 0) {
        s_out_on = 0u;
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

int csd_33220a_out_q(scpi_t *c)
{
    SCPI_ResultUInt32(c, s_out_on);
    return SCPI_RES_OK;
}

int csd_33220a_pol_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER);
        return SCPI_RES_ERR;
    }
    if (len >= 3 && (s[0] == 'N' || s[0] == 'n'))      s_polarity = 0u;
    else if (len >= 3 && (s[0] == 'I' || s[0] == 'i')) s_polarity = 1u;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_pol_q(scpi_t *c)
{
    return fg_out_str(c, s_polarity ? "INV" : "NORM");
}

int csd_33220a_unsupported(scpi_t *c)
{
    SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    return SCPI_RES_ERR;
}

/* ---- FUNCtion ---- */
int csd_33220a_func_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER);
        return SCPI_RES_ERR;
    }
    if (len >= 3 && (s[0] == 'S' || s[0] == 's') && (s[1] == 'I' || s[1] == 'i'))      s_shape = CSD_GEN_MODE_SINE;
    else if (len >= 3 && (s[0] == 'S' || s[0] == 's') && (s[1] == 'Q' || s[1] == 'q')) s_shape = CSD_GEN_MODE_SQUARE;
    else if (len >= 4 && (s[0] == 'R' || s[0] == 'r'))                                  s_shape = CSD_GEN_MODE_RAMP;
    else if (len >= 4 && (s[0] == 'P' || s[0] == 'p'))                                  s_shape = CSD_GEN_MODE_PULSE;
    else if (len >= 4 && (s[0] == 'N' || s[0] == 'n'))                                  s_shape = CSD_GEN_MODE_NOISE;
    else if (len >= 2 && (s[0] == 'D' || s[0] == 'd'))                                  s_shape = CSD_GEN_MODE_DC;
    else if (len >= 4 && (s[0] == 'U' || s[0] == 'u'))                                  s_shape = CSD_GEN_MODE_USER;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    if (s_out_on && fg_apply() != 0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

int csd_33220a_func_q(scpi_t *c) { return fg_out_str(c, shape_name(s_shape)); }

int csd_33220a_sq_dcyc_set(scpi_t *c)
{
    double v = 50.0;
    if (!SCPI_ParamDouble(c, &v, TRUE) || v < 1.0 || v > 99.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_sq_dcyc = v;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_sq_dcyc_q(scpi_t *c) { SCPI_ResultDouble(c, s_sq_dcyc); return SCPI_RES_OK; }

int csd_33220a_ramp_sym_set(scpi_t *c)
{
    double v = 50.0;
    if (!SCPI_ParamDouble(c, &v, TRUE) || v < 0.0 || v > 100.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_ramp_sym = v;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_ramp_sym_q(scpi_t *c) { SCPI_ResultDouble(c, s_ramp_sym); return SCPI_RES_OK; }

/* ---- FREQuency & PHASe ---- */
int csd_33220a_freq_set(scpi_t *c)
{
    double f = 0.0;
    unsigned fs = active_fs();
    if (!SCPI_ParamDouble(c, &f, TRUE) || f < 1.0 || f > (double)fs * 0.5) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_freq_hz = f;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_freq_q(scpi_t *c) { SCPI_ResultDouble(c, s_freq_hz); return SCPI_RES_OK; }

int csd_33220a_phase_set(scpi_t *c)
{
    double p = 0.0;
    if (!SCPI_ParamDouble(c, &p, TRUE) || p < -360.0 || p > 360.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_phase_deg = p;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_phase_q(scpi_t *c) { SCPI_ResultDouble(c, s_phase_deg); return SCPI_RES_OK; }

/* ---- VOLTage ---- */
int csd_33220a_volt_set(scpi_t *c)
{
    double v = 0.0;
    if (!SCPI_ParamDouble(c, &v, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER);
        return SCPI_RES_ERR;
    }
    double vpp = unit_to_vpp(v, s_unit);
    if (vpp <= 0.0 || vpp > CSD_33220A_VPP_FS + 1e-6) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_vpp = vpp;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_volt_q(scpi_t *c)
{
    SCPI_ResultDouble(c, vpp_to_unit(s_vpp, s_unit));
    return SCPI_RES_OK;
}

int csd_33220a_offs_set(scpi_t *c)
{
    double v = 0.0;
    if (!SCPI_ParamDouble(c, &v, TRUE) || fabs(v) > CSD_33220A_VPK_FS + 1e-6) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_offset_v = v;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_offs_q(scpi_t *c) { SCPI_ResultDouble(c, s_offset_v); return SCPI_RES_OK; }

int csd_33220a_high_set(scpi_t *c)
{
    double hi = 0.0;
    if (!SCPI_ParamDouble(c, &hi, TRUE) || fabs(hi) > CSD_33220A_VPK_FS + 1e-6) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    double lo = s_offset_v - s_vpp * 0.5;
    if (hi <= lo) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_vpp = hi - lo;
    s_offset_v = 0.5 * (hi + lo);
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_high_q(scpi_t *c) { SCPI_ResultDouble(c, s_offset_v + s_vpp * 0.5); return SCPI_RES_OK; }

int csd_33220a_low_set(scpi_t *c)
{
    double lo = 0.0;
    if (!SCPI_ParamDouble(c, &lo, TRUE) || fabs(lo) > CSD_33220A_VPK_FS + 1e-6) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    double hi = s_offset_v + s_vpp * 0.5;
    if (lo >= hi) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_vpp = hi - lo;
    s_offset_v = 0.5 * (hi + lo);
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_low_q(scpi_t *c) { SCPI_ResultDouble(c, s_offset_v - s_vpp * 0.5); return SCPI_RES_OK; }

int csd_33220a_unit_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER);
        return SCPI_RES_ERR;
    }
    if (len >= 3 && (s[0] == 'V' || s[0] == 'v') && (s[1] == 'P' || s[1] == 'p'))      s_unit = UNIT_VPP;
    else if (len >= 4 && (s[0] == 'V' || s[0] == 'v') && (s[1] == 'R' || s[1] == 'r')) s_unit = UNIT_VRMS;
    else if (len >= 3 && (s[0] == 'D' || s[0] == 'd'))                                  s_unit = UNIT_DBM;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    return SCPI_RES_OK;
}

int csd_33220a_unit_q(scpi_t *c)
{
    return fg_out_str(c, s_unit == UNIT_VRMS ? "VRMS" : (s_unit == UNIT_DBM ? "DBM" : "VPP"));
}

/* ---- PULSe ---- */
int csd_33220a_puls_dcyc_set(scpi_t *c)
{
    double v = 50.0;
    if (!SCPI_ParamDouble(c, &v, TRUE) || v < 1.0 || v > 99.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_puls_dcyc = v;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_puls_dcyc_q(scpi_t *c) { SCPI_ResultDouble(c, s_puls_dcyc); return SCPI_RES_OK; }

int csd_33220a_puls_widt_set(scpi_t *c)
{
    double w = 0.0;
    if (!SCPI_ParamDouble(c, &w, TRUE) || w <= 0.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    double pct = w * s_freq_hz * 100.0;
    if (pct < 1.0 || pct > 99.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_puls_dcyc = pct;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_puls_widt_q(scpi_t *c)
{
    SCPI_ResultDouble(c, (s_puls_dcyc / 100.0) / s_freq_hz);
    return SCPI_RES_OK;
}

int csd_33220a_puls_per_set(scpi_t *c)
{
    double p = 0.0;
    unsigned fs = active_fs();
    if (!SCPI_ParamDouble(c, &p, TRUE) || p <= 0.0) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    double f = 1.0 / p;
    if (f < 1.0 || f > (double)fs * 0.5) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    s_freq_hz = f;
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}

int csd_33220a_puls_per_q(scpi_t *c) { SCPI_ResultDouble(c, 1.0 / s_freq_hz); return SCPI_RES_OK; }

/* ---- APPLy ---- */
static int apply_common(scpi_t *c, unsigned mode)
{
    double f = s_freq_hz, a = vpp_to_unit(s_vpp, s_unit), off = s_offset_v;
    if (SCPI_ParamDouble(c, &f, FALSE)) {
        unsigned fs = active_fs();
        if (mode != CSD_GEN_MODE_DC && mode != CSD_GEN_MODE_NOISE) {
            if (f < 1.0 || f > (double)fs * 0.5) {
                SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
                return SCPI_RES_ERR;
            }
            s_freq_hz = f;
        }
        if (SCPI_ParamDouble(c, &a, FALSE)) {
            double vpp = unit_to_vpp(a, s_unit);
            if (mode != CSD_GEN_MODE_DC && (vpp <= 0.0 || vpp > CSD_33220A_VPP_FS + 1e-6)) {
                SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
                return SCPI_RES_ERR;
            }
            if (mode != CSD_GEN_MODE_DC) s_vpp = vpp;
            if (SCPI_ParamDouble(c, &off, FALSE)) {
                if (fabs(off) > CSD_33220A_VPK_FS + 1e-6) {
                    SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
                    return SCPI_RES_ERR;
                }
                s_offset_v = off;
            }
        }
    }
    s_shape = mode;
    s_out_on = 1u;
    if (fg_apply() != 0) {
        s_out_on = 0u;
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

int csd_33220a_apply_sin(scpi_t *c)  { return apply_common(c, CSD_GEN_MODE_SINE); }
int csd_33220a_apply_squ(scpi_t *c)  { return apply_common(c, CSD_GEN_MODE_SQUARE); }
int csd_33220a_apply_ramp(scpi_t *c) { return apply_common(c, CSD_GEN_MODE_RAMP); }
int csd_33220a_apply_puls(scpi_t *c) { return apply_common(c, CSD_GEN_MODE_PULSE); }
int csd_33220a_apply_nois(scpi_t *c) { return apply_common(c, CSD_GEN_MODE_NOISE); }
int csd_33220a_apply_dc(scpi_t *c)   { return apply_common(c, CSD_GEN_MODE_DC); }

int csd_33220a_apply_q(scpi_t *c)
{
    char buf[96];
    snprintf(buf, sizeof buf, "\"%s %.3f,%.4f,%.4f\"",
             shape_name(s_shape), s_freq_hz, vpp_to_unit(s_vpp, s_unit), s_offset_v);
    return fg_out_str(c, buf);
}

/* ---- Phase 2: SWEep, BURSt, TRIGger (*TRG) ---- */
int csd_33220a_swe_state_set(scpi_t *c)
{
    scpi_bool_t on = FALSE;
    if (!SCPI_ParamBool(c, &on, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    s_sweep_en = on ? 1u : 0u;
    if (s_sweep_en) s_burst_en = 0u; /* 33220A mutual exclusion */
    if (s_out_on && fg_apply() != 0) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    return SCPI_RES_OK;
}
int csd_33220a_swe_state_q(scpi_t *c) { SCPI_ResultUInt32(c, s_sweep_en); return SCPI_RES_OK; }

int csd_33220a_swe_spac_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER); return SCPI_RES_ERR; }
    if (len >= 3 && (s[0] == 'L' || s[0] == 'l') && (s[1] == 'I' || s[1] == 'i'))      s_sweep_domain = CSD_GEN_DOMAIN_LIN;
    else if (len >= 3 && (s[0] == 'L' || s[0] == 'l') && (s[1] == 'O' || s[1] == 'o')) s_sweep_domain = CSD_GEN_DOMAIN_LOG;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    if (s_out_on && s_sweep_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_swe_spac_q(scpi_t *c) { return fg_out_str(c, s_sweep_domain == CSD_GEN_DOMAIN_LOG ? "LOG" : "LIN"); }

int csd_33220a_swe_time_set(scpi_t *c)
{
    double t = 0.0;
    if (!SCPI_ParamDouble(c, &t, TRUE) || t < 0.001 || t > 500.0) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_sweep_time_s = t;
    if (s_out_on && s_sweep_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_swe_time_q(scpi_t *c) { SCPI_ResultDouble(c, s_sweep_time_s); return SCPI_RES_OK; }

int csd_33220a_fstart_set(scpi_t *c)
{
    double f = 0.0; unsigned fs = active_fs();
    if (!SCPI_ParamDouble(c, &f, TRUE) || f < 1.0 || f > (double)fs * 0.5) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_freq_start = f;
    if (s_out_on && s_sweep_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_fstart_q(scpi_t *c) { SCPI_ResultDouble(c, s_freq_start); return SCPI_RES_OK; }

int csd_33220a_fstop_set(scpi_t *c)
{
    double f = 0.0; unsigned fs = active_fs();
    if (!SCPI_ParamDouble(c, &f, TRUE) || f < 1.0 || f > (double)fs * 0.5) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_freq_stop = f;
    if (s_out_on && s_sweep_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_fstop_q(scpi_t *c) { SCPI_ResultDouble(c, s_freq_stop); return SCPI_RES_OK; }

int csd_33220a_bur_state_set(scpi_t *c)
{
    scpi_bool_t on = FALSE;
    if (!SCPI_ParamBool(c, &on, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    s_burst_en = on ? 1u : 0u;
    if (s_burst_en) s_sweep_en = 0u;
    if (s_out_on && fg_apply() != 0) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    return SCPI_RES_OK;
}
int csd_33220a_bur_state_q(scpi_t *c) { SCPI_ResultUInt32(c, s_burst_en); return SCPI_RES_OK; }

int csd_33220a_bur_mode_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER); return SCPI_RES_ERR; }
    if (len >= 4 && (s[0] == 'T' || s[0] == 't')) return SCPI_RES_OK;
    SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); /* GATED not supported */
    return SCPI_RES_ERR;
}
int csd_33220a_bur_mode_q(scpi_t *c) { return fg_out_str(c, "TRIG"); }

int csd_33220a_bur_ncyc_set(scpi_t *c)
{
    uint32_t n = 0u;
    if (!SCPI_ParamUInt32(c, &n, TRUE) || n < 1u || n > 50000u) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_burst_ncyc = n;
    if (s_out_on && s_burst_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_bur_ncyc_q(scpi_t *c) { SCPI_ResultUInt32(c, s_burst_ncyc); return SCPI_RES_OK; }

int csd_33220a_bur_per_set(scpi_t *c)
{
    double p = 0.0;
    if (!SCPI_ParamDouble(c, &p, TRUE) || p < 0.001 || p > 500.0) { SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE); return SCPI_RES_ERR; }
    s_burst_per_s = p;
    if (s_out_on && s_burst_en) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_bur_per_q(scpi_t *c) { SCPI_ResultDouble(c, s_burst_per_s); return SCPI_RES_OK; }

int csd_33220a_trig_src_set(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER); return SCPI_RES_ERR; }
    if (len >= 3 && (s[0] == 'I' || s[0] == 'i'))      s_trig_bus = 0u;
    else if (len >= 3 && (s[0] == 'B' || s[0] == 'b')) s_trig_bus = 1u;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; } /* EXT rejected */
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}
int csd_33220a_trig_src_q(scpi_t *c) { return fg_out_str(c, s_trig_bus ? "BUS" : "IMM"); }

int csd_33220a_trg(scpi_t *c)
{
    (void)c;
    csd_gen_trigger();
    return SCPI_RES_OK;
}

/* ---- Phase 3: Internal Modulation (AM, FM, PM, FSK, PWM) ---- */
static int mod_state_set(scpi_t *c, unsigned mtype)
{
    scpi_bool_t on = FALSE;
    if (!SCPI_ParamBool(c, &on, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    if (on) { s_mod_type = mtype; s_sweep_en = 0u; s_burst_en = 0u; }
    else if (s_mod_type == mtype) { s_mod_type = CSD_GEN_MOD_OFF; }
    if (s_out_on) fg_apply();
    return SCPI_RES_OK;
}
static int mod_src_int_only(scpi_t *c)
{
    const char *s = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &s, &len, TRUE)) { SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER); return SCPI_RES_ERR; }
    if (len >= 3 && (s[0] == 'I' || s[0] == 'i')) return SCPI_RES_OK;
    SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); /* EXT not supported */
    return SCPI_RES_ERR;
}
int csd_33220a_mod_src_set(scpi_t *c) { return mod_src_int_only(c); }
int csd_33220a_mod_src_q(scpi_t *c)   { return fg_out_str(c, "INT"); }

int csd_33220a_am_state_set(scpi_t *c)  { return mod_state_set(c, CSD_GEN_MOD_AM); }
int csd_33220a_am_state_q(scpi_t *c)    { SCPI_ResultUInt32(c, s_mod_type == CSD_GEN_MOD_AM); return SCPI_RES_OK; }
int csd_33220a_am_depth_set(scpi_t *c)  { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<0||v>100){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_am_depth=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_am_depth_q(scpi_t *c)    { SCPI_ResultDouble(c, s_am_depth); return SCPI_RES_OK; }
int csd_33220a_am_freq_set(scpi_t *c)   { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>20000){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_am_freq=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_am_freq_q(scpi_t *c)     { SCPI_ResultDouble(c, s_am_freq); return SCPI_RES_OK; }

int csd_33220a_fm_state_set(scpi_t *c)  { return mod_state_set(c, CSD_GEN_MOD_FM); }
int csd_33220a_fm_state_q(scpi_t *c)    { SCPI_ResultUInt32(c, s_mod_type == CSD_GEN_MOD_FM); return SCPI_RES_OK; }
int csd_33220a_fm_dev_set(scpi_t *c)    { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<0||v>active_fs()*0.25){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_fm_dev=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_fm_dev_q(scpi_t *c)      { SCPI_ResultDouble(c, s_fm_dev); return SCPI_RES_OK; }
int csd_33220a_fm_freq_set(scpi_t *c)   { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>20000){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_fm_freq=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_fm_freq_q(scpi_t *c)     { SCPI_ResultDouble(c, s_fm_freq); return SCPI_RES_OK; }

int csd_33220a_pm_state_set(scpi_t *c)  { return mod_state_set(c, CSD_GEN_MOD_PM); }
int csd_33220a_pm_state_q(scpi_t *c)    { SCPI_ResultUInt32(c, s_mod_type == CSD_GEN_MOD_PM); return SCPI_RES_OK; }
int csd_33220a_pm_dev_set(scpi_t *c)    { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<0||v>360){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_pm_dev=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_pm_dev_q(scpi_t *c)      { SCPI_ResultDouble(c, s_pm_dev); return SCPI_RES_OK; }
int csd_33220a_pm_freq_set(scpi_t *c)   { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>20000){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_pm_freq=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_pm_freq_q(scpi_t *c)     { SCPI_ResultDouble(c, s_pm_freq); return SCPI_RES_OK; }

int csd_33220a_fsk_state_set(scpi_t *c) { return mod_state_set(c, CSD_GEN_MOD_FSK); }
int csd_33220a_fsk_state_q(scpi_t *c)   { SCPI_ResultUInt32(c, s_mod_type == CSD_GEN_MOD_FSK); return SCPI_RES_OK; }
int csd_33220a_fsk_freq_set(scpi_t *c)  { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>active_fs()*0.5){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_fsk_freq=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_fsk_freq_q(scpi_t *c)    { SCPI_ResultDouble(c, s_fsk_freq); return SCPI_RES_OK; }
int csd_33220a_fsk_rate_set(scpi_t *c)  { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>20000){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_fsk_rate=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_fsk_rate_q(scpi_t *c)    { SCPI_ResultDouble(c, s_fsk_rate); return SCPI_RES_OK; }

int csd_33220a_pwm_state_set(scpi_t *c) { return mod_state_set(c, CSD_GEN_MOD_PWM); }
int csd_33220a_pwm_state_q(scpi_t *c)   { SCPI_ResultUInt32(c, s_mod_type == CSD_GEN_MOD_PWM); return SCPI_RES_OK; }
int csd_33220a_pwm_dev_set(scpi_t *c)   { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<0||v>49){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_pwm_dev=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_pwm_dev_q(scpi_t *c)     { SCPI_ResultDouble(c, s_pwm_dev); return SCPI_RES_OK; }
int csd_33220a_pwm_freq_set(scpi_t *c)  { double v=0; if (!SCPI_ParamDouble(c,&v,TRUE)||v<1||v>20000){SCPI_ErrorPush(c,SCPI_ERROR_DATA_OUT_OF_RANGE);return SCPI_RES_ERR;} s_pwm_freq=v; if(s_out_on)fg_apply(); return SCPI_RES_OK; }
int csd_33220a_pwm_freq_q(scpi_t *c)    { SCPI_ResultDouble(c, s_pwm_freq); return SCPI_RES_OK; }

/* ---- Phase 4: DATA VOLATILE / DATA:DAC VOLATILE & APPLy:USER ---- */
int csd_33220a_apply_user(scpi_t *c) { return apply_common(c, CSD_GEN_MODE_USER); }

int csd_33220a_data_vol(scpi_t *c)
{
    const char *name = NULL; size_t len = 0;
    if (!SCPI_ParamCharacters(c, &name, &len, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_MISSING_PARAMETER);
        return SCPI_RES_ERR;
    }
    unsigned n = 0u;
    double v = 0.0;
    while (n < CSD_GEN_ARB_MAX_LEN && SCPI_ParamDouble(c, &v, FALSE)) {
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        csd_gen_arb_write(n++, (int)(v * 2147483647.0));
    }
    if (n < 2u) {
        SCPI_ErrorPush(c, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    csd_gen_arb_commit(n);
    if (s_out_on && s_shape == CSD_GEN_MODE_USER) fg_apply();
    return SCPI_RES_OK;
}
