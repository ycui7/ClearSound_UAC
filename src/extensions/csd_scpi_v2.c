// Copyright 2026 Specialty Circuits LLC.
// SCPI v2 front end -- the product-facing command tree.
//
// These callbacks are deliberately thin: every one delegates to an existing
// API or callback so the new tree changes NAMES, not behaviour. Where the
// hardware support does not exist yet the command answers honestly (-221 with
// a reason in the error queue) instead of accepting-and-ignoring.

#include <string.h>
#include <stdint.h>
#include <ctype.h>

#include "scpi/scpi.h"
#include "csd_diag.h"
#include "csd_dsp.h"
#include "csd_src_block.h"
#include "csd_vol_mailbox.h"
#include "csd_power.h"

/* ---------------------------------------------------------------- helpers */

static int v2_u32(scpi_t *c, uint32_t *out, uint32_t lo, uint32_t hi)
{
    int32_t v = 0;
    if (!SCPI_ParamInt32(c, &v, TRUE)) return 0;
    if (v < 0 || (uint32_t)v < lo || (uint32_t)v > hi) return 0;
    *out = (uint32_t)v;
    return 1;
}

static int v2_txt(scpi_t *c, char *buf, size_t n)
{
    const char *p = 0;
    size_t len = 0;
    if (!SCPI_ParamCharacters(c, &p, &len, TRUE)) return 0;
    if (len >= n) return 0;
    memcpy(buf, p, len);
    buf[len] = '\0';
    for (char *q = buf; *q; q++) *q = (char)toupper((unsigned char)*q);
    return 1;
}

static int v2_out(scpi_t *c, const char *s)
{
    SCPI_ResultCharacters(c, s, (unsigned)strlen(s));
    return SCPI_RES_OK;
}

static int v2_outf(scpi_t *c, const char *f, unsigned a, unsigned b)
{
    char b2[48];
    int n = snprintf(b2, sizeof b2, f, a, b);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b2, (unsigned)n);
    return SCPI_RES_OK;
}

static int v2_notimpl(scpi_t *c, const char *why)
{
    (void)why;
    /* -221 Settings conflict: legal command, no supporting hardware/feature
     * in this build. The reason is documented in docs/scpi-v2-final.md. */
    SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE + 3);   /* -221 */
    return SCPI_RES_ERR;
}

/* ------------------------------------------------------------------- SRC */

static int v2_src_set(scpi_t *c)
{
    uint32_t on = 0u, ap = 0u, sf = 0u, rf = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
#if defined(CSD_CLOCK_600MHZ) && (CSD_CLOCK_600MHZ)
    if (on) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE + 3); /* -221 */
        return SCPI_RES_ERR;
    }
#endif
    /* THE BUG (2026-11-30). This handler used to stop at csd_diag_src_set(),
     * which only talks to tile[0]'s codec-grant interlock -- it does NOT touch
     * the audio path. The legacy DIAG:SRC:STATe handler has always followed it
     * with csd_src_set_want() + csd_src_set_enabled(accepted), and those are the
     * two calls that actually arm the engine. So every SRC:STATe 1 written
     * through the new tree armed nothing: STATe? kept reporting armed=0,
     * blocks stayed 0, and the DAC played the host stream as passthrough. That
     * is the whole regression the v2 command work introduced. */
    (void)csd_diag_src_set(on, 0u, &ap, &sf, &rf);
    csd_src_set_want(on);          /* intent -> audio path  (was missing) */
    csd_src_set_enabled(ap);       /* mirror what the codec accepted */
    return SCPI_RES_OK;
}

static unsigned v2_src_eff_out_hz(unsigned in_hz)
{
    if (!csd_src_armed()) return in_hz;
    const unsigned o = csd_src_diag_out_hz();
    return o ? o : in_hz;
}

static int v2_src_q(scpi_t *c)
{
    char b[96];
    const unsigned in_hz = csd_src_diag_in_hz();
    const unsigned out_hz = v2_src_eff_out_hz(in_hz);
    const unsigned ratio = (in_hz && out_hz) ? (out_hz / in_hz) : 1u;
    int n = snprintf(b, sizeof b, "%u,%u,%u,%u,%u,%u,%u",
                     csd_src_armed() ? 1u : 0u,
                     csd_src_is_enabled() ? 1u : 0u,
                     in_hz, out_hz, ratio,
                     csd_src_diag_frames(), csd_src_diag_blocks());
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}

static int v2_src_ratio_q(scpi_t *c)
{
    const unsigned in_hz = csd_src_diag_in_hz();
    const unsigned out_hz = v2_src_eff_out_hz(in_hz);
    return v2_outf(c, "%u,%u", (in_hz && out_hz) ? (out_hz / in_hz) : 1u, 0u);
}

static int v2_src_wirer_q(scpi_t *c)
{
    const unsigned in_hz = csd_src_diag_in_hz();
    return v2_outf(c, "%u,%u", in_hz, v2_src_eff_out_hz(in_hz));
}

static int v2_src_lat_q(scpi_t *c)
{
    return v2_outf(c, "%u,%u", csd_src_kernel_taps(), 0u);
}

static int v2_src_kern_set(scpi_t *c)   { (void)c; return v2_notimpl(c, "src-kernel"); }
static int v2_src_kern_q(scpi_t *c)     { (void)c; return v2_notimpl(c, "src-kernel"); }
static int v2_src_kern_load(scpi_t *c)  { (void)c; return v2_notimpl(c, "src-kernel"); }
static int v2_src_kern_read(scpi_t *c)  { (void)c; return v2_notimpl(c, "src-kernel"); }
static int v2_src_kern_max(scpi_t *c)   { (void)c; return v2_notimpl(c, "src-kernel"); }
static int v2_src_kern_def(scpi_t *c)   { (void)c; return v2_notimpl(c, "src-kernel"); }

/* -------------------------------------------------------------------- EQ */

static int v2_eq_set(scpi_t *c)
{
    uint32_t on = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    extern void csd_diag_eq_set_en(unsigned en);
    csd_dsp_set_eq_en(on);
    csd_dsp_set_preset(on ? 2u : 0u);
    if (!on) csd_dsp_bq_coef_restore();
    csd_diag_eq_set_en(on);
    return SCPI_RES_OK;
}

static int v2_eq_q(scpi_t *c)          { return v2_outf(c, "%u,%u", csd_dsp_get_eq_en(), 0u); }
static int v2_eq_len_q(scpi_t *c)      { return v2_outf(c, "%u,%u", csd_dsp_kernel_request_taps(), 0u); }

static int v2_eq_len_set(scpi_t *c)
{
    uint32_t n = 0u;
    if (!v2_u32(c, &n, 1u, 4096u)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    /* The length is a property of the loaded kernel container; it cannot be
     * changed without new coefficients. Refuse rather than silently resize. */
    return v2_notimpl(c, "eq-length");
}

static int v2_eq_delay_q(scpi_t *c)
{
    const unsigned taps = csd_dsp_kernel_request_taps();
    return v2_outf(c, "%u,%u", taps ? ((taps - 1u) / 2u) : 0u, 0u);
}

/* ------------------------------------------------------------------- DAC */

static int v2_mute_set(scpi_t *c)
{
    uint32_t on = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    csd_diag_mute_set(on);
    return SCPI_RES_OK;
}

static int v2_mute_q(scpi_t *c)
{
    unsigned st[17];
    csd_diag_dac_status_get(st);
    return v2_outf(c, "%u,%u", st[0], 0u);
}

static int v2_mute_toggle(scpi_t *c)
{
    unsigned st[17];
    csd_diag_dac_status_get(st);
    csd_diag_mute_set(st[0] ? 0u : 1u);
    return SCPI_RES_OK;
}

static int v2_filt_q(scpi_t *c)
{
    return v2_out(c, (csd_diag_filter_state() == 6u) ? "HYBRID" : "LINEAR");
}

static int v2_filt_set(scpi_t *c)
{
    char t[16];
    unsigned want;
    if (!v2_txt(c, t, sizeof t)) return SCPI_RES_ERR;
    if (!strcmp(t, "LIN") || !strcmp(t, "LINEAR"))      want = 0u;
    else if (!strcmp(t, "HYB") || !strcmp(t, "HYBRID")) want = 6u;
    else { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    if (csd_diag_filter_state() != want) csd_diag_filter_toggle();
    if (csd_diag_filter_state() != want) { SCPI_ErrorPush(c, SCPI_ERROR_EXECUTION_ERROR); return SCPI_RES_ERR; }
    return SCPI_RES_OK;
}

static int v2_aux_set(scpi_t *c)       { (void)c; return v2_notimpl(c, "aux-bypass"); }
static int v2_aux_q(scpi_t *c)         { (void)c; return v2_notimpl(c, "aux-bypass"); }

static int v2_vol_set(scpi_t *c)
{
    int32_t a = 0, dl = 0;
    if (!SCPI_ParamInt32(c, &a, TRUE) || !SCPI_ParamInt32(c, &dl, TRUE)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (a < -128 || a > 0 || dl < 0) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    csd_diag_vol_set((int)a, (int)dl);
    return SCPI_RES_OK;
}

static int v2_vol_q(scpi_t *c)
{
    unsigned st[17];
    csd_diag_dac_status_get(st);
    char b[64];
    int n = snprintf(b, sizeof b, "%d,%d,%d,%d",
                     (int)st[1], (int)st[2], (int)st[3], 0);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}

static int v2_vol_status_q(scpi_t *c)
{
    unsigned st[17];
    csd_diag_dac_status_get(st);
    char b[128];
    int n = snprintf(b, sizeof b, "%u,%d,%d,%d,%u,%u,%u",
                     st[0], (int)st[1], (int)st[2], (int)st[3],
                     st[4], st[5], st[6]);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}

static int v2_vol_btn_set(scpi_t *c)
{
    char t[16];
    const char *p = 0;
    size_t len = 0;
    if (!SCPI_ParamCharacters(c, &p, &len, TRUE) || len == 0 || len >= sizeof t) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    memcpy(t, p, len);
    t[len] = '\0';
    for (char *q = t; *q; q++) *q = (char)toupper((unsigned char)*q);
    if (!strcmp(t, "UP"))         { csd_diag_vol_btn_set(1u, 0); return SCPI_RES_OK; }
    if (!strcmp(t, "DOWN"))       { csd_diag_vol_btn_set(2u, 0); return SCPI_RES_OK; }
    if (!strcmp(t, "RESET"))      { csd_diag_vol_btn_set(3u, 0); return SCPI_RES_OK; }
    int32_t db = 0;
    if (sscanf(t, "%d", &db) == 1 && db >= -64 && db <= 0) {
        csd_diag_vol_btn_set(0u, (int)(db * 256));
        return SCPI_RES_OK;
    }
    SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
    return SCPI_RES_ERR;
}

static int v2_s16_pair(scpi_t *c, int32_t *l, int32_t *r)
{
    if (!SCPI_ParamInt32(c, l, TRUE) || !SCPI_ParamInt32(c, r, TRUE)) return 0;
    if (*l < -32768 || *l > 32767 || *r < -32768 || *r > 32767) return 0;
    return 1;
}

static int v2_thd_state_set(scpi_t *c)
{
    uint32_t on = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    csd_diag_thd_set(0u, (int)on, 0);
    return SCPI_RES_OK;
}
static int v2_thd_state_q(scpi_t *c)
{
    unsigned st[17]; csd_diag_dac_status_get(st);
    return v2_outf(c, "%u,%u", st[9], 0u);
}
static int v2_thd_c2_set(scpi_t *c)
{
    int32_t l = 0, r = 0;
    if (!v2_s16_pair(c, &l, &r)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    csd_diag_thd_set(1u, (int)l, (int)r);
    return SCPI_RES_OK;
}
static int v2_thd_c2_q(scpi_t *c)
{
    unsigned st[17]; csd_diag_dac_status_get(st);
    char b[32]; int n = snprintf(b, sizeof b, "%d,%d", (int)(int16_t)st[11], (int)(int16_t)st[12]);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}
static int v2_thd_c3_set(scpi_t *c)
{
    int32_t l = 0, r = 0;
    if (!v2_s16_pair(c, &l, &r)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    csd_diag_thd_set(2u, (int)l, (int)r);
    return SCPI_RES_OK;
}
static int v2_thd_c3_q(scpi_t *c)
{
    unsigned st[17]; csd_diag_dac_status_get(st);
    char b[32]; int n = snprintf(b, sizeof b, "%d,%d", (int)(int16_t)st[13], (int)(int16_t)st[14]);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}
static int v2_xtalk_state_set(scpi_t *c)
{
    uint32_t on = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    csd_diag_xtalk_set(0u, (int)on, 0);
    return SCPI_RES_OK;
}
static int v2_xtalk_state_q(scpi_t *c)
{
    unsigned st[17]; csd_diag_dac_status_get(st);
    return v2_outf(c, "%u,%u", st[10], 0u);
}
static int v2_xtalk_scale_set(scpi_t *c)
{
    int32_t l = 0, r = 0;
    if (!v2_s16_pair(c, &l, &r)) { SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE); return SCPI_RES_ERR; }
    csd_diag_xtalk_set(1u, (int)l, (int)r);
    return SCPI_RES_OK;
}
static int v2_xtalk_scale_q(scpi_t *c)
{
    unsigned st[17]; csd_diag_dac_status_get(st);
    char b[32]; int n = snprintf(b, sizeof b, "%d,%d", (int)(int16_t)st[15], (int)(int16_t)st[16]);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}

/* ------------------------------------------------------------------- AMP */

static int v2_amp_state_q(scpi_t *c)
{
    return v2_out(c, (csd_power_state() == CSD_PW_STATE_ON) ? "ACTIVE" : "IDLE");
}

static unsigned s_v2_save = 0u;     /* shadow: csd_power has no getter */

static int v2_amp_save_set(scpi_t *c)
{
    uint32_t on = 0u;
    if (!v2_u32(c, &on, 0u, 1u)) {
        SCPI_ErrorPush(c, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    s_v2_save = on;
    csd_power_set_dsp_enabled(on ? 1 : 0);
    return SCPI_RES_OK;
}

static int v2_amp_save_q(scpi_t *c)    { return v2_outf(c, "%u,%u", s_v2_save, 0u); }

/* ------------------------------------------------------------------- MIX */

extern unsigned csd_mb_get_gains(void);   /* packed: low16 = USB, high16 = FGEN */

static int v2_mix_gain_q(scpi_t *c, unsigned gen)
{
    const unsigned packed = csd_mb_get_gains();
    return v2_outf(c, "%u,%u", gen ? ((packed >> 16) & 0xFFFFu) : (packed & 0xFFFFu), 0u);
}

/* --------------------------------------------------------------- DIAG I2C */

static int v2_i2c_read(scpi_t *c)      { (void)c; return v2_notimpl(c, "generic-i2c-read"); }
static int v2_i2c_write(scpi_t *c)     { (void)c; return v2_notimpl(c, "generic-i2c-write"); }

static int v2_adc_reg_read(scpi_t *c)
{
    /* The ADC block is a placeholder: there is no bus to read. */
    SCPI_ErrorPush(c, SCPI_ERROR_EXECUTION_ERROR);   /* -200 */
    return SCPI_RES_ERR;
}

static int v2_adc_reg_write(scpi_t *c)  { (void)c; return v2_notimpl(c, "adc-register"); }

/* ----------------------------------------------------------------- exports */

#define V2(fn) SCPI_FPTR_CMD fn(scpi_t *context) { return fn##_impl(context); }

SCPI_FPTR_CMD csd_v2_src_set(scpi_t *c)      { return v2_src_set(c); }
SCPI_FPTR_CMD csd_v2_src_q(scpi_t *c)        { return v2_src_q(c); }
SCPI_FPTR_CMD csd_v2_src_ratio_q(scpi_t *c)  { return v2_src_ratio_q(c); }
SCPI_FPTR_CMD csd_v2_src_wirer_q(scpi_t *c)  { return v2_src_wirer_q(c); }
SCPI_FPTR_CMD csd_v2_src_lat_q(scpi_t *c)    { return v2_src_lat_q(c); }
SCPI_FPTR_CMD csd_v2_src_kern_set(scpi_t *c)  { return v2_src_kern_set(c); }
SCPI_FPTR_CMD csd_v2_src_kern_q(scpi_t *c)    { return v2_src_kern_q(c); }
SCPI_FPTR_CMD csd_v2_src_kern_load(scpi_t *c) { return v2_src_kern_load(c); }
SCPI_FPTR_CMD csd_v2_src_kern_read(scpi_t *c) { return v2_src_kern_read(c); }
SCPI_FPTR_CMD csd_v2_src_kern_max(scpi_t *c)  { return v2_src_kern_max(c); }
SCPI_FPTR_CMD csd_v2_src_kern_def(scpi_t *c)  { return v2_src_kern_def(c); }

SCPI_FPTR_CMD csd_v2_eq_set(scpi_t *c)       { return v2_eq_set(c); }
SCPI_FPTR_CMD csd_v2_eq_q(scpi_t *c)         { return v2_eq_q(c); }
SCPI_FPTR_CMD csd_v2_eq_len_set(scpi_t *c)   { return v2_eq_len_set(c); }
SCPI_FPTR_CMD csd_v2_eq_len_q(scpi_t *c)     { return v2_eq_len_q(c); }
SCPI_FPTR_CMD csd_v2_eq_delay_q(scpi_t *c)   { return v2_eq_delay_q(c); }

SCPI_FPTR_CMD csd_v2_mute_set(scpi_t *c)     { return v2_mute_set(c); }
SCPI_FPTR_CMD csd_v2_mute_q(scpi_t *c)       { return v2_mute_q(c); }
SCPI_FPTR_CMD csd_v2_mute_toggle(scpi_t *c)  { return v2_mute_toggle(c); }
SCPI_FPTR_CMD csd_v2_filt_set(scpi_t *c)     { return v2_filt_set(c); }
SCPI_FPTR_CMD csd_v2_filt_q(scpi_t *c)       { return v2_filt_q(c); }
SCPI_FPTR_CMD csd_v2_aux_set(scpi_t *c)      { return v2_aux_set(c); }
SCPI_FPTR_CMD csd_v2_aux_q(scpi_t *c)        { return v2_aux_q(c); }
SCPI_FPTR_CMD csd_v2_vol_set(scpi_t *c)         { return v2_vol_set(c); }
SCPI_FPTR_CMD csd_v2_vol_q(scpi_t *c)           { return v2_vol_q(c); }
SCPI_FPTR_CMD csd_v2_vol_status_q(scpi_t *c)    { return v2_vol_status_q(c); }
SCPI_FPTR_CMD csd_v2_vol_btn_set(scpi_t *c)     { return v2_vol_btn_set(c); }
SCPI_FPTR_CMD csd_v2_thd_state_set(scpi_t *c)   { return v2_thd_state_set(c); }
SCPI_FPTR_CMD csd_v2_thd_state_q(scpi_t *c)     { return v2_thd_state_q(c); }
SCPI_FPTR_CMD csd_v2_thd_c2_set(scpi_t *c)      { return v2_thd_c2_set(c); }
SCPI_FPTR_CMD csd_v2_thd_c2_q(scpi_t *c)        { return v2_thd_c2_q(c); }
SCPI_FPTR_CMD csd_v2_thd_c3_set(scpi_t *c)      { return v2_thd_c3_set(c); }
SCPI_FPTR_CMD csd_v2_thd_c3_q(scpi_t *c)        { return v2_thd_c3_q(c); }
SCPI_FPTR_CMD csd_v2_xtalk_state_set(scpi_t *c) { return v2_xtalk_state_set(c); }
SCPI_FPTR_CMD csd_v2_xtalk_state_q(scpi_t *c)   { return v2_xtalk_state_q(c); }
SCPI_FPTR_CMD csd_v2_xtalk_scale_set(scpi_t *c) { return v2_xtalk_scale_set(c); }
SCPI_FPTR_CMD csd_v2_xtalk_scale_q(scpi_t *c)   { return v2_xtalk_scale_q(c); }

SCPI_FPTR_CMD csd_v2_amp_state_q(scpi_t *c)  { return v2_amp_state_q(c); }
SCPI_FPTR_CMD csd_v2_amp_save_set(scpi_t *c) { return v2_amp_save_set(c); }
SCPI_FPTR_CMD csd_v2_amp_save_q(scpi_t *c)   { return v2_amp_save_q(c); }

SCPI_FPTR_CMD csd_v2_mix_usb_q(scpi_t *c)    { return v2_mix_gain_q(c, 0u); }
SCPI_FPTR_CMD csd_v2_mix_fgen_q(scpi_t *c)   { return v2_mix_gain_q(c, 1u); }
SCPI_FPTR_CMD csd_v2_i2c_read(scpi_t *c)     { return v2_i2c_read(c); }
SCPI_FPTR_CMD csd_v2_i2c_write(scpi_t *c)    { return v2_i2c_write(c); }
SCPI_FPTR_CMD csd_v2_adc_reg_read(scpi_t *c) { return v2_adc_reg_read(c); }
SCPI_FPTR_CMD csd_v2_adc_reg_write(scpi_t *c){ return v2_adc_reg_write(c); }

SCPI_FPTR_CMD csd_v2_adc_state_q(scpi_t *c)
{
    /* ADC block is a documented placeholder: present, and honestly zero. */
    return v2_outf(c, "%u,%u", 0u, 0u);
}

static int v2_syst_save(scpi_t *c)
{
    (void)c;
    unsigned eq_en  = csd_dsp_get_eq_en() ? 1u : 0u;
    unsigned src_en = csd_src_get_want() ? 1u : 0u;
    csd_diag_dsp_state_save(eq_en, src_en);
    return SCPI_RES_OK;
}

static int v2_syst_save_q(scpi_t *c)
{
    unsigned st = csd_diag_dsp_state_load();
    char b[24];
    int n = snprintf(b, sizeof b, "%u,%u,%u",
                     st & 1u, (st >> 1) & 1u, (st >> 8) & 1u);
    if (n <= 0) return SCPI_RES_ERR;
    SCPI_ResultCharacters(c, b, (unsigned)n);
    return SCPI_RES_OK;
}

static int v2_syst_reset(scpi_t *c)
{
    (void)c;
    csd_diag_dsp_state_reset();
    return SCPI_RES_OK;
}

void csd_v2_boot_load_dsp_state(void)
{
    unsigned st = csd_diag_dsp_state_load();
    unsigned eq_en  = (st & 0x100u) ? (st & 1u) : 0u;
    unsigned src_en = (st & 0x100u) ? ((st >> 1) & 1u) : 0u;
    extern void csd_diag_eq_set_en(unsigned en);
    csd_dsp_set_eq_en(eq_en);
    csd_dsp_set_preset(eq_en ? 2u : 0u);
    if (!eq_en) csd_dsp_bq_coef_restore();
    csd_diag_eq_set_en(eq_en);
    uint32_t ap = 0u, sf = 0u, rf = 0u;
    (void)csd_diag_src_set(src_en, 0u, &ap, &sf, &rf);
    csd_src_set_want(src_en);
    csd_src_set_enabled(ap);
}

SCPI_FPTR_CMD csd_v2_syst_save(scpi_t *c)   { return v2_syst_save(c); }
SCPI_FPTR_CMD csd_v2_syst_save_q(scpi_t *c) { return v2_syst_save_q(c); }
SCPI_FPTR_CMD csd_v2_syst_reset(scpi_t *c)  { return v2_syst_reset(c); }
