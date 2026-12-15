/* On-device Equalizer APO recipe -> FIR kernel synthesizer (tile[0]).
 *
 * Pure 32-bit fixed-point math (Q30 coefficients & biquad state, int64_t
 * intermediate MACs for >140 dB dynamic range; zero libm / floating-point).
 * Implements the exact RBJ Audio EQ Cookbook / Equalizer APO BiQuad.cpp
 * formulas and cascades all enabled bands onto a unit impulse directly into
 * t0_k_word[].
 */
#include <stdint.h>
#include "csd_dsp.h"
#include "csd_eq_t0.h"
#include "csd_eq_gen.h"
#include "csd_trim_store.h"

typedef struct {
    unsigned on;
    unsigned type;
    unsigned fc_mhz;   /* Hz * 1000 */
    int      gain_mdb; /* dB * 1000 */
    unsigned q_milli;  /* Q * 1000 (or BW_oct * 1000 if is_bw=1) */
    unsigned is_bw;
} eq_band_t;

typedef struct {
    int32_t b0, b1, b2, a1, a2; /* Q28 (allows |coeff| up to 7.99) */
    int64_t z1, z2;             /* Q30 state with 64-bit headroom   */
} bq_sec_t;

static int       g_preamp_mdb = 0;
static eq_band_t g_bands[CSD_EQ_GEN_MAX_BANDS];
static unsigned  g_phase_lin  = 0u;  /* 0 = MINimum, 1 = LINear */
static unsigned  g_req_taps   = 0u;  /* 0 = MAX for target fs   */

/* ---- 32-bit fixed-point transcendental helpers (Q30) -------------------- */
#define Q30 (1LL << 30)
#define Q28 (1LL << 28)

/* Multiply two Q30 numbers -> Q30 (rounded to nearest) */
static inline int64_t q30_mul(int64_t a, int64_t b)
{
    int64_t p = a * b;
    return (p >= 0) ? ((p + (1LL << 29)) >> 30) : -((-p + (1LL << 29)) >> 30);
}

/* Divide Q30 / Q30 -> Q30 (rounded to nearest) */
static inline int64_t q30_div(int64_t a, int64_t b)
{
    if (b == 0) return 0;
    int neg = ((a < 0) ^ (b < 0));
    uint64_t ua = (uint64_t)(a < 0 ? -a : a);
    uint64_t ub = (uint64_t)(b < 0 ? -b : b);
    uint64_t q = ((ua << 30) + (ub >> 1)) / ub;
    return neg ? -(int64_t)q : (int64_t)q;
}

/* Integer sqrt of Q30 (>=0) -> Q30 (exact 32-bit Newton-Raphson) */
static int64_t q30_sqrt(int64_t x)
{
    if (x <= 0) return 0;
    uint64_t v = (uint64_t)x << 30; /* Q60 -> sqrt is Q30 */
    uint64_t r = 1ULL << 30;
    for (int i = 0; i < 16; i++) {
        if (r == 0) break;
        r = (r + v / r) >> 1;
    }
    return (int64_t)r;
}

/* sin(x) and cos(x) for x in [0, pi] in Q30 (pi_q30 = 3373259426).
 * Uses 7th-order minimax/Taylor polynomial on [-pi/2, pi/2] -> < 1e-8 error. */
#define PI_Q30      3373259426LL
#define HALF_PI_Q30 1686629713LL

static int64_t q30_sin(int64_t x)
{
    /* Reduce x in [0, pi] to [0, pi/2] using sin(pi - x) = sin(x) */
    if (x > HALF_PI_Q30) x = PI_Q30 - x;
    int64_t x2 = q30_mul(x, x);
    /* x * (1 - x^2/6 + x^4/120 - x^6/5040 + x^8/362880) */
    int64_t t = Q30 / 362880;
    t = Q30 / 5040 - q30_mul(x2, t);
    t = Q30 / 120  - q30_mul(x2, t);
    t = Q30 / 6    - q30_mul(x2, t);
    t = Q30        - q30_mul(x2, t);
    return q30_mul(x, t);
}

static int64_t q30_cos(int64_t x)
{
    int neg = 0;
    if (x > HALF_PI_Q30) { x = PI_Q30 - x; neg = 1; }
    int64_t x2 = q30_mul(x, x);
    /* 1 - x^2/2 + x^4/24 - x^6/720 + x^8/40320 */
    int64_t t = Q30 / 40320;
    t = Q30 / 720 - q30_mul(x2, t);
    t = Q30 / 24  - q30_mul(x2, t);
    t = Q30 / 2   - q30_mul(x2, t);
    t = Q30       - q30_mul(x2, t);
    return neg ? -t : t;
}

/* exp(x) in Q30 for |x| <= 8 (range-reduced by e = 2^k * exp(r)) */
static int64_t q30_exp(int64_t x)
{
    /* ln(2) in Q30 = 744261118 */
    const int64_t LN2_Q30 = 744261118LL;
    int k = 0;
    while (x > LN2_Q30 / 2)  { x -= LN2_Q30; k++; }
    while (x < -LN2_Q30 / 2) { x += LN2_Q30; k--; }
    /* 8th-order Horner on [-ln2/2, ln2/2] -> < 1 LSB error in Q30 */
    int64_t t = Q30 / 40320;
    t = (Q30 / 5040) + q30_mul(x, t);
    t = (Q30 / 720)  + q30_mul(x, t);
    t = (Q30 / 120)  + q30_mul(x, t);
    t = (Q30 / 24)   + q30_mul(x, t);
    t = (Q30 / 6)    + q30_mul(x, t);
    t = (Q30 / 2)    + q30_mul(x, t);
    t = Q30          + q30_mul(x, t);
    t = Q30          + q30_mul(x, t);
    if (k > 0) return t << k;
    if (k < 0) return (t + (1LL << (-k - 1))) >> (-k);
    return t;
}

/* 10^(mdb / (div_db * 1000)) in Q30: e.g. div_db=20 for preamp, 40 for RBJ A */
static int64_t q30_db_to_lin(int mdb, int div_db)
{
    /* ln(10) in Q30 = round(2.302585092994046 * 2^30) = 2472381974 */
    int64_t x = ((int64_t)mdb * 2472381974LL) / ((int64_t)div_db * 1000LL);
    return q30_exp(x);
}

static int64_t q30_sinh(int64_t x)
{
    return (q30_exp(x) - q30_exp(-x)) >> 1;
}

void csd_eq_gen_clear(void)
{
    g_preamp_mdb = 0;
    for (unsigned i = 0u; i < CSD_EQ_GEN_MAX_BANDS; i++) {
        g_bands[i].on = 0u;
        g_bands[i].type = CSD_EQ_FTYPE_NONE;
        g_bands[i].fc_mhz = 1000000u;
        g_bands[i].gain_mdb = 0;
        g_bands[i].q_milli = 707u;
        g_bands[i].is_bw = 0u;
    }
}

void csd_eq_gen_set_preamp_milli(int gain_mdb)
{
    g_preamp_mdb = gain_mdb;
}

void csd_eq_gen_set_band(unsigned idx, unsigned en, unsigned type,
                         unsigned fc_mhz, int gain_mdb, unsigned q_milli)
{
    if (idx >= CSD_EQ_GEN_MAX_BANDS) return;
    unsigned is_bw = (q_milli & 0x80000000u) ? 1u : 0u;
    unsigned qv = q_milli & 0x7FFFFFFFu;
    g_bands[idx].on       = en ? 1u : 0u;
    g_bands[idx].type     = type;
    g_bands[idx].fc_mhz   = fc_mhz;
    g_bands[idx].gain_mdb = gain_mdb;
    g_bands[idx].q_milli  = (qv > 0u) ? qv : 707u;
    g_bands[idx].is_bw    = is_bw;
}

void csd_eq_gen_set_opts(unsigned phase_lin, unsigned req_taps)
{
    g_phase_lin = phase_lin ? 1u : 0u;
    g_req_taps  = req_taps;
}

static int bq_design(bq_sec_t *s, const eq_band_t *b, unsigned fs)
{
    if (!b->on || b->type == CSD_EQ_FTYPE_NONE) return 0;
    if (b->fc_mhz == 0u || (uint64_t)b->fc_mhz >= (uint64_t)fs * 495ULL) return 0;

    /* w0 = 2*pi*fc / fs in Q30 */
    int64_t w0 = ((int64_t)b->fc_mhz * (2LL * PI_Q30)) / ((int64_t)fs * 1000LL);
    int64_t cw = q30_cos(w0);
    int64_t sw = q30_sin(w0);
    if (sw < 100) sw = 100;

    int64_t alpha;
    if (b->is_bw) {
        /* alpha = sw * sinh(ln(2)/2 * bw * w0 / sw) */
        const int64_t LN2_HALF_Q30 = 372130559LL;
        int64_t bw_q30 = ((int64_t)b->q_milli * Q30) / 1000LL;
        int64_t arg = q30_mul(q30_mul(LN2_HALF_Q30, bw_q30), q30_div(w0, sw));
        alpha = q30_mul(sw, q30_sinh(arg));
    } else {
        int64_t q_q30 = ((int64_t)b->q_milli * Q30) / 1000LL;
        if (q_q30 < (Q30 / 100)) q_q30 = (Q30 * 707) / 1000;
        alpha = q30_div(sw, q_q30 << 1);
    }

    int64_t A    = q30_db_to_lin(b->gain_mdb, 40);
    int64_t sqA2 = q30_mul(q30_sqrt(A), alpha) << 1;

    int64_t b0 = Q30, b1 = 0, b2 = 0;
    int64_t a0 = Q30, a1 = 0, a2 = 0;

    switch (b->type) {
    case CSD_EQ_FTYPE_PK:
        b0 = Q30 + q30_mul(alpha, A);
        b1 = -(cw << 1);
        b2 = Q30 - q30_mul(alpha, A);
        a0 = Q30 + q30_div(alpha, A);
        a1 = -(cw << 1);
        a2 = Q30 - q30_div(alpha, A);
        break;
    case CSD_EQ_FTYPE_LP:
        b0 = (Q30 - cw) >> 1;
        b1 = Q30 - cw;
        b2 = (Q30 - cw) >> 1;
        a0 = Q30 + alpha;
        a1 = -(cw << 1);
        a2 = Q30 - alpha;
        break;
    case CSD_EQ_FTYPE_HP:
        b0 = (Q30 + cw) >> 1;
        b1 = -(Q30 + cw);
        b2 = (Q30 + cw) >> 1;
        a0 = Q30 + alpha;
        a1 = -(cw << 1);
        a2 = Q30 - alpha;
        break;
    case CSD_EQ_FTYPE_BP:
        b0 = alpha;
        b1 = 0;
        b2 = -alpha;
        a0 = Q30 + alpha;
        a1 = -(cw << 1);
        a2 = Q30 - alpha;
        break;
    case CSD_EQ_FTYPE_NO:
        b0 = Q30;
        b1 = -(cw << 1);
        b2 = Q30;
        a0 = Q30 + alpha;
        a1 = -(cw << 1);
        a2 = Q30 - alpha;
        break;
    case CSD_EQ_FTYPE_LS: {
        int64_t Ap1 = A + Q30, Am1 = A - Q30;
        int64_t Am1_cw = q30_mul(Am1, cw), Ap1_cw = q30_mul(Ap1, cw);
        b0 = q30_mul(A, Ap1 - Am1_cw + sqA2);
        b1 = q30_mul(A, Am1 - Ap1_cw) << 1;
        b2 = q30_mul(A, Ap1 - Am1_cw - sqA2);
        a0 = Ap1 + Am1_cw + sqA2;
        a1 = -((Am1 + Ap1_cw) << 1);
        a2 = Ap1 + Am1_cw - sqA2;
        break;
    }
    case CSD_EQ_FTYPE_HS: {
        int64_t Ap1 = A + Q30, Am1 = A - Q30;
        int64_t Am1_cw = q30_mul(Am1, cw), Ap1_cw = q30_mul(Ap1, cw);
        b0 = q30_mul(A, Ap1 + Am1_cw + sqA2);
        b1 = -(q30_mul(A, Am1 + Ap1_cw) << 1);
        b2 = q30_mul(A, Ap1 + Am1_cw - sqA2);
        a0 = Ap1 - Am1_cw + sqA2;
        a1 = (Am1 - Ap1_cw) << 1;
        a2 = Ap1 - Am1_cw - sqA2;
        break;
    }
    case CSD_EQ_FTYPE_AP:
        b0 = Q30 - alpha;
        b1 = -(cw << 1);
        b2 = Q30 + alpha;
        a0 = Q30 + alpha;
        a1 = -(cw << 1);
        a2 = Q30 - alpha;
        break;
    default:
        return 0;
    }

    if (a0 == 0) return 0;
    /* Normalize to Q28 so coefficients up to +/-7.99 fit in int32_t */
    s->b0 = (int32_t)((b0 << 28) / a0);
    s->b1 = (int32_t)((b1 << 28) / a0);
    s->b2 = (int32_t)((b2 << 28) / a0);
    s->a1 = (int32_t)((a1 << 28) / a0);
    s->a2 = (int32_t)((a2 << 28) / a0);
    s->z1 = 0;
    s->z2 = 0;
    return 1;
}

static inline int64_t q28_mul(int32_t c, int64_t x)
{
    int64_t p = (int64_t)c * x;
    return (p >= 0) ? ((p + (1LL << 27)) >> 28) : -((-p + (1LL << 27)) >> 28);
}

static inline int64_t bq_step(bq_sec_t *s, int64_t x)
{
    int64_t y = q28_mul(s->b0, x) + s->z1;
    s->z1 = q28_mul(s->b1, x) - q28_mul(s->a1, y) + s->z2;
    s->z2 = q28_mul(s->b2, x) - q28_mul(s->a2, y);
    return y;
}

static unsigned max_taps_for_fs(unsigned hz)
{
    if (hz <= 48000u)  return CSD_KERNEL_FIR_TAPS_AT_48;
    if (hz <= 96000u)  return CSD_KERNEL_FIR_TAPS_AT_96;
    if (hz <= 192000u) return CSD_KERNEL_FIR_TAPS_AT_192;
    return CSD_KERNEL_FIR_TAPS_AT_384;
}

static inline int32_t sat_i32(int64_t v)
{
    if (v >  2147483647LL) return  2147483647;
    if (v < -2147483648LL) return -2147483647 - 1;
    return (int32_t)v;
}

/* Convert Q30 linear magnitude (1.0 = Q30) to compensating volume offset in
 * 8.8 dB: db8 = round(-20 * log10(mag / Q30) * 256), clamped to [-24, +24] dB. */
static int q30_mag_to_comp_db8(int64_t mag)
{
    if (mag <= 1024) return 24 * 256;
    int exp2 = 0;
    while (mag >= (Q30 << 1)) { mag >>= 1; exp2++; }
    while (mag < Q30)         { mag <<= 1; exp2--; }
    /* f = (mag - Q30) in [0, Q30); log2(1+f) via 3-term minimax in Q16. */
    int64_t f = (mag - Q30) >> 14; /* Q16 in [0, 65536) */
    int64_t f2 = (f * f) >> 16;
    int64_t f3 = (f2 * f) >> 16;
    /* Degree-3 minimax fit to log2(1+F) on F in [0,1), coefficients in Q16.
     * (LS/Remez balance: max error 7.8e-4 in log2 units -> 1.2 units in 8.8 dB.) */
    int64_t frac = ((93363LL * f - 38618LL * f2 + 10842LL * f3) >> 16); /* Q16 */
    int64_t log2_q16 = ((int64_t)exp2 << 16) + frac;
    /* -20 * log10(2) * 256 = -1541.2736 -> -1541 */
    int db8 = (int)((-1541LL * log2_q16 + (log2_q16 < 0 ? -32768LL : 32768LL)) >> 16);
    if (db8 >  24 * 256) db8 =  24 * 256;
    if (db8 < -24 * 256) db8 = -24 * 256;
    return db8;
}

static void synth_for_fs(unsigned hz)
{
    unsigned lim = max_taps_for_fs(hz);
    if (lim > CSD_KERNEL_MAX_TAPS) lim = CSD_KERNEL_MAX_TAPS;
    unsigned taps = (g_req_taps > 0u && g_req_taps <= lim) ? g_req_taps : lim;

    bq_sec_t secs[CSD_EQ_GEN_MAX_BANDS];
    unsigned nsec = 0u;
    for (unsigned i = 0u; i < CSD_EQ_GEN_MAX_BANDS; i++) {
        if (bq_design(&secs[nsec], &g_bands[i], hz)) nsec++;
    }

    int64_t pre = q30_db_to_lin(g_preamp_mdb, 20); /* Q30 */
    int64_t w1k = ((PI_Q30 << 1) * 1000LL) / (int64_t)hz; /* 2*pi*1000/fs in Q30 */
    int64_t re1k = 0, im1k = 0;

    if (!g_phase_lin) {
        for (unsigned n = 0u; n < taps; n++) {
            int64_t x = (n == 0u) ? pre : 0;
            for (unsigned k = 0u; k < nsec; k++) x = bq_step(&secs[k], x);
            int32_t qi = sat_i32(x);
            csd_eq_t0_coef_write(n, qi);
            int64_t ang = (w1k * (int64_t)n) % (PI_Q30 << 1);
            re1k += q30_mul(qi, q30_cos(ang));
            im1k += q30_mul(qi, q30_sin(ang));
        }
    } else {
        unsigned half = taps / 2u;
        for (unsigned n = 0u; n < taps; n++) csd_eq_t0_coef_write(n, 0);
        for (unsigned n = 0u; n < half; n++) {
            int64_t x = (n == 0u) ? pre : 0;
            for (unsigned k = 0u; k < nsec; k++) x = bq_step(&secs[k], x);
            int64_t w = (Q30 + q30_cos((PI_Q30 * (int64_t)n) / (int64_t)half)) >> 1;
            int64_t v = q30_mul(x, w);
            if (n > 0u) v >>= 1;
            int32_t qi = sat_i32(v);
            csd_eq_t0_coef_write(half + n, qi);
            if (n > 0u && half >= n) csd_eq_t0_coef_write(half - n, qi);
            int64_t ang = (w1k * (int64_t)n) % (PI_Q30 << 1);
            int64_t term = q30_mul(qi, q30_cos(ang));
            re1k += (n == 0u) ? term : (term << 1);
        }
    }

    int64_t mag1k;
    if (g_phase_lin) {
        mag1k = (re1k < 0 ? -re1k : re1k);
    } else {
        /* Sums over 4096 taps can exceed Q30 by >2x; scale before squaring
         * so re^2/im^2 stay within signed 64-bit, then restore the exponent. */
        int sh = 0;
        while (re1k > Q30 || re1k < -Q30 || im1k > Q30 || im1k < -Q30) {
            re1k >>= 1;
            im1k >>= 1;
            sh++;
        }
        mag1k = q30_sqrt(q30_mul(re1k, re1k) + q30_mul(im1k, im1k));
        if (sh > 0) mag1k <<= sh;
    }
    csd_eq_t0_set_vol_off_db8(q30_mag_to_comp_db8(mag1k));
    csd_eq_t0_save_rate(hz, taps);
}

int csd_eq_gen_apply(int fs_hz)
{
    static const unsigned all_rates[8] = {
        44100u, 48000u, 88200u, 96000u, 176400u, 192000u, 352800u, 384000u
    };
    if (fs_hz == -1) {
        for (unsigned i = 0u; i < 8u; i++) {
            synth_for_fs(all_rates[i]);
        }
        return 1;
    }
    for (unsigned i = 0u; i < 8u; i++) {
        if ((int)all_rates[i] == fs_hz) {
            synth_for_fs(all_rates[i]);
            return 1;
        }
    }
    return 0;
}

/* Populate QSPI flash with the factory-default 100 Hz +3 dB linear-phase bass
 * low-shelf (Preamp -3 dB, LSC Fc 100 Hz Gain +3 dB Q 0.707, MAX taps) across
 * all 8 sample rates if flash has no persisted EQ kernel yet. */
void csd_eq_gen_init_default(void)
{
    unsigned taps = 0u;
    int tmp[64];
    if (csd_eq_flash_load(384000u, &taps, tmp, 64u)) {
        return; /* Already populated in QSPI flash */
    }
    csd_eq_gen_clear();
    csd_eq_gen_set_preamp_milli(-3000);
    csd_eq_gen_set_band(0u, 1u, CSD_EQ_FTYPE_LS, 100000u, 3000, 500u); /* 1st-order (6 dB/oct) */
    csd_eq_gen_set_opts(1u, 0u); /* linear phase, MAX taps per rate */
    (void)csd_eq_gen_apply(-1);
}
