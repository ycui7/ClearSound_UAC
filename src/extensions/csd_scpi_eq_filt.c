/* Equalizer APO recipe SCPI commands (EQ:FILTer:*).
 * Parses standard Equalizer APO lines ("Preamp: ...", "Filter [n]: ON PK Fc ...")
 * on tile[1] and forwards scalar band parameters to tile[0] (csd_eq_gen.c)
 * for biquad-to-FIR synthesis and per-rate QSPI flash persistence.
 */
#include <string.h>
#include "scpi/scpi.h"
#include "csd_diag.h"
#include "csd_eq_gen.h"

static unsigned s_next_band = 0u;
static unsigned s_phase_lin = 0u;
static unsigned s_req_taps  = 0u;

static int eq_is_sp(char c)  { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
static int eq_is_dig(char c) { return c >= '0' && c <= '9'; }
static char eq_to_lo(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static __attribute__((noinline)) int eq_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (eq_to_lo(*a) != eq_to_lo(*b)) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int eq_is_valid_fs(int fs)
{
    static const int rates[8] = {
        44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000
    };
    for (int i = 0; i < 8; i++)
        if (rates[i] == fs) return 1;
    return 0;
}

static __attribute__((noinline)) unsigned eq_parse_type(const char *tok)
{
    if (eq_ieq(tok, "PK") || eq_ieq(tok, "PEQ") || eq_ieq(tok, "PEAK")) return CSD_EQ_FTYPE_PK;
    if (eq_ieq(tok, "LP") || eq_ieq(tok, "LPQ") || eq_ieq(tok, "LPAS")) return CSD_EQ_FTYPE_LP;
    if (eq_ieq(tok, "HP") || eq_ieq(tok, "HPQ") || eq_ieq(tok, "HPAS")) return CSD_EQ_FTYPE_HP;
    if (eq_ieq(tok, "BP") || eq_ieq(tok, "BPAS"))                       return CSD_EQ_FTYPE_BP;
    if (eq_ieq(tok, "NO") || eq_ieq(tok, "NOTCH"))                      return CSD_EQ_FTYPE_NO;
    if (eq_ieq(tok, "LS") || eq_ieq(tok, "LSC") || eq_ieq(tok, "LSH"))  return CSD_EQ_FTYPE_LS;
    if (eq_ieq(tok, "HS") || eq_ieq(tok, "HSC") || eq_ieq(tok, "HSH"))  return CSD_EQ_FTYPE_HS;
    if (eq_ieq(tok, "AP"))                                              return CSD_EQ_FTYPE_AP;
    if (eq_ieq(tok, "NONE"))                                            return CSD_EQ_FTYPE_NONE;
    return 0xFFu;
}

static int eq_tokenize(char *buf, char *toks[], int max_toks)
{
    int n = 0;
    char *p = buf;
    while (*p && n < max_toks) {
        while (*p && (eq_is_sp(*p) || *p == ':')) p++;
        if (!*p) break;
        toks[n++] = p;
        while (*p && !eq_is_sp(*p) && *p != ':') p++;
        if (*p) *p++ = '\0';
    }
    return n;
}

scpi_result_t csd_scpi_eq_filt_clear(scpi_t *ctx)
{
    (void)ctx;
    s_next_band = 0u;
    csd_diag_eq_gen_clear();
    return SCPI_RES_OK;
}

static __attribute__((noinline)) int eq_parse_milli(const char *s)
{
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') { s++; }
    long ip = 0, fp = 0, div = 1;
    while (*s >= '0' && *s <= '9') { ip = ip * 10 + (*s - '0'); s++; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            if (div < 1000) { fp = fp * 10 + (*s - '0'); div *= 10; }
            s++;
        }
    }
    long res = ip * 1000 + fp * (1000 / div);
    return (int)(neg ? -res : res);
}

scpi_result_t csd_scpi_eq_filt_add(scpi_t *ctx)
{
    const char *str = NULL;
    size_t len = 0;
    if (!SCPI_ParamCharacters(ctx, &str, &len, TRUE)) return SCPI_RES_ERR;
    if (len == 0 || len >= 160) {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    char buf[160];
    memcpy(buf, str, len);
    buf[len] = '\0';

    char *tok[20];
    int nt = eq_tokenize(buf, tok, 20);
    if (nt < 2) {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    /* "Preamp: -3.5 dB" */
    if (eq_ieq(tok[0], "Preamp")) {
        int mdb = eq_parse_milli(tok[1]);
        if (mdb < -40000 || mdb > 20000) {
            SCPI_ErrorPush(ctx, -222);
            return SCPI_RES_ERR;
        }
        csd_diag_eq_gen_preamp(mdb);
        return SCPI_RES_OK;
    }

    /* "Filter [n]: ON|OFF <Type> Fc <Hz> [Hz] [Gain <dB> [dB]] [Q <q> | BW Oct <bw>]" */
    if (!eq_ieq(tok[0], "Filter")) {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    int i = 1;
    unsigned idx = s_next_band;
    if (i < nt && eq_is_dig(tok[i][0])) {
        long bnum = 0;
        const char *q = tok[i];
        while (eq_is_dig(*q)) { bnum = bnum * 10 + (*q - '0'); q++; }
        if (bnum < 1 || bnum > (long)CSD_EQ_GEN_MAX_BANDS) {
            SCPI_ErrorPush(ctx, -222);
            return SCPI_RES_ERR;
        }
        idx = (unsigned)(bnum - 1);
        i++;
    } else {
        if (s_next_band < CSD_EQ_GEN_MAX_BANDS) s_next_band++;
    }
    if (idx >= CSD_EQ_GEN_MAX_BANDS || i + 1 >= nt) {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    unsigned on = 0u;
    if (eq_ieq(tok[i], "ON") || eq_ieq(tok[i], "1")) on = 1u;
    else if (eq_ieq(tok[i], "OFF") || eq_ieq(tok[i], "0")) on = 0u;
    else {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    i++;

    unsigned ftype = eq_parse_type(tok[i++]);
    if (ftype == 0xFFu) {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    int fc_m = 1000000, gain_m = 0, q_m = 707;
    while (i < nt) {
        if (eq_ieq(tok[i], "Fc") && i + 1 < nt) {
            fc_m = eq_parse_milli(tok[++i]);
            i++;
            if (i < nt && eq_ieq(tok[i], "Hz")) i++;
        } else if (eq_ieq(tok[i], "Gain") && i + 1 < nt) {
            gain_m = eq_parse_milli(tok[++i]);
            i++;
            if (i < nt && eq_ieq(tok[i], "dB")) i++;
        } else if (eq_ieq(tok[i], "Q") && i + 1 < nt) {
            q_m = eq_parse_milli(tok[++i]);
            i++;
        } else if (eq_ieq(tok[i], "BW") && i + 1 < nt) {
            i++;
            if (i < nt && eq_ieq(tok[i], "Oct")) i++;
            if (i < nt) {
                int bw_m = eq_parse_milli(tok[i++]);
                if (bw_m > 10) {
                    /* Pass raw BW in milli-octaves to tile[0] (bit 31 = is_bw)
                     * for exact 64-bit double sinh() conversion. */
                    q_m = (int)((unsigned)bw_m | 0x80000000u);
                }
            }
        } else {
            i++;
        }
    }

    unsigned q_mag = (unsigned)q_m & 0x7FFFFFFFu;
    if (fc_m <= 0 || fc_m > 192000000 || q_mag < 50u || q_mag > 100000u || gain_m < -40000 || gain_m > 24000) {
        SCPI_ErrorPush(ctx, -222);
        return SCPI_RES_ERR;
    }

    csd_diag_eq_gen_band(idx, on, ftype,
                         (unsigned)fc_m, gain_m, (unsigned)q_m);
    return SCPI_RES_OK;
}

scpi_result_t csd_scpi_eq_filt_phase(scpi_t *ctx)
{
    const char *s = NULL;
    size_t len = 0;
    if (!SCPI_ParamCharacters(ctx, &s, &len, TRUE)) return SCPI_RES_ERR;
    if (len >= 3 && (s[0] == 'L' || s[0] == 'l')) s_phase_lin = 1u;
    else if (len >= 3 && (s[0] == 'M' || s[0] == 'm')) s_phase_lin = 0u;
    else {
        SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    csd_diag_eq_gen_opts(s_phase_lin, s_req_taps);
    return SCPI_RES_OK;
}

scpi_result_t csd_scpi_eq_filt_length(scpi_t *ctx)
{
    int32_t t = 0;
    if (SCPI_ParamInt32(ctx, &t, FALSE)) {
        if (t < 1 || t > 4096) {
            SCPI_ErrorPush(ctx, -222);
            return SCPI_RES_ERR;
        }
        s_req_taps = (unsigned)t;
    } else {
        const char *s = NULL;
        size_t len = 0;
        if (!SCPI_ParamCharacters(ctx, &s, &len, TRUE) || len < 3 ||
            (s[0] != 'M' && s[0] != 'm')) {
            SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
        }
        s_req_taps = 0u; /* MAX */
    }
    csd_diag_eq_gen_opts(s_phase_lin, s_req_taps);
    return SCPI_RES_OK;
}

scpi_result_t csd_scpi_eq_filt_apply(scpi_t *ctx)
{
    int32_t fs_list[8];
    int count = 0;
    int all = 0;

    int32_t v = 0;
    if (!SCPI_ParamInt32(ctx, &v, TRUE)) return SCPI_RES_ERR;
    while (1) {
        if (v == -1) {
            all = 1;
        } else if (eq_is_valid_fs(v)) {
            if (count < 8) fs_list[count++] = v;
        } else {
            SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
        }
        if (!SCPI_ParamInt32(ctx, &v, FALSE)) break;
    }

    if (all) {
        csd_diag_eq_gen_apply(-1);
    } else {
        for (int i = 0; i < count; i++) {
            csd_diag_eq_gen_apply(fs_list[i]);
        }
    }
    return SCPI_RES_OK;
}
