/* Tile[0] dual-core L/R EQ engine + lock-free SPSC ring.
 * Runs L on one logical core and R on a second logical core on tile[0]
 * with barrier-synchronized epoch adoption so L and R cursors never skew.
 */
#include <string.h>
#include <stdint.h>
#include "xmath/filter.h"
#include "csd_dsp.h"
#include "csd_eq_t0.h"
#include "csd_trim_store.h"

#define CSD_T0_RING_LOG2 6
#define CSD_T0_RING_LEN  (1u << CSD_T0_RING_LOG2)
#define CSD_T0_RING_MASK (CSD_T0_RING_LEN - 1u)

static int t0_rin[CSD_T0_RING_LEN][2];
static int t0_rout[CSD_T0_RING_LEN][2];
static volatile unsigned t0_wr_pub;
static volatile unsigned t0_rd[2];
static volatile unsigned t0_done[2];
static unsigned t0_wr_loc;
static unsigned t0_ord_loc;
static unsigned t0_gen_loc;
static volatile unsigned t0_gen;
static volatile unsigned t0_engaged;

/* Control plane state (written by AudioHwRemoteTile0 / decouple, read by workers).
 * Double-buffered kernel store: the control side fills one bank while the
 * workers can still copy the previously published bank. Bank A stays at its
 * original .dp.bss address so the hot-object layout does not move; bank B is
 * appended to the tail-only .dp.bss.large section. */
static volatile int32_t  t0_k_word[CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static volatile int32_t  t0_k_word_b[CSD_KERNEL_MAX_TAPS]
    __attribute__((section(".dp.bss.large"), aligned(8)));
static volatile unsigned t0_k_ws  __attribute__((section(".dp.bss.large")));
static volatile unsigned t0_k_pub __attribute__((section(".dp.bss.large")));
static volatile unsigned t0_k_taps = 1u;
static volatile unsigned t0_k_en   = 0u; /* 0 = unity bypass, 1 = user kernel */
static volatile unsigned t0_eq_en  = 1u;
static volatile int      t0_eq_vol_off_db8 = 0;
static volatile unsigned t0_k_seq  = 0u;
static volatile unsigned t0_dsd    = 0u;

/* Per-worker VPU FIR state + barrier handshake. */
static int32_t t0_k_live[2][CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static int32_t t0_fir_hist[2][CSD_KERNEL_MAX_TAPS] __attribute__((aligned(8)));
static filter_fir_s32_t t0_fir_vpu[2];
static unsigned t0_applied_seq[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
static volatile unsigned t0_cfg_done[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
static int t0_ready[2] = { 0, 0 };

/* DoP bypass is detected inside the EQ workers, off the audio (decouple)
 * hot path. Both channels are checked on the same ring slot so a vote needs
 * both channels on the same frame (as the removed producer-side check did).
 * 4 consecutive marked frames enter bypass; 8 unmarked frames leave it.
 * Matcher accepts the spec marker in byte 3 (lib_xua DSD_MASK) and the
 * app-level DOP_MARK layout (byte0 == byte2, both 0x05/0xFA). */
typedef struct { unsigned cnt; unsigned leave; unsigned bypass; unsigned expect; } t0_dop_state_t;
/* Keep new state out of .dp.bss.4 so the hot objects' relative layout does
 * not move (tail-only section on tile[0]). */
static t0_dop_state_t t0_dop_st[2] __attribute__((section(".dp.bss.large")));
static unsigned t0_live_taps[2] __attribute__((section(".dp.bss.large")));

unsigned csd_eq_t0_stage_r;

static unsigned t0_dop_marker(unsigned s)
{
    unsigned b3 = s >> 24;
    if (b3 == 0x05u || b3 == 0xFAu) return b3;
    unsigned lo = s & 0xffu;
    if (lo == 0x05u || lo == 0xFAu) {
        if (lo == ((s >> 16) & 0xffu)) return lo;
    }
    return 0u;
}

static void t0_dop_restart(unsigned ch)
{
    unsigned taps = t0_live_taps[ch];
    if (t0_ready[ch] && taps > 0u && taps <= CSD_KERNEL_MAX_TAPS) {
        memset(t0_fir_hist[ch], 0, sizeof t0_fir_hist[ch]);
        filter_fir_s32_init(&t0_fir_vpu[ch], t0_fir_hist[ch],
                            taps, t0_k_live[ch], 0);
    }
}

unsigned csd_eq_t0_handoff(unsigned l, unsigned r)
{
    if (t0_dsd || !t0_engaged) {
        csd_eq_t0_stage_r = r;
        return l;
    }

    unsigned g = t0_gen;
    if (g != t0_gen_loc) {
        t0_gen_loc = g;
        t0_ord_loc = t0_wr_loc;
    }

    unsigned d0 = t0_done[0];
    unsigned d1 = t0_done[1];
    if ((t0_wr_loc - d0) >= CSD_T0_RING_LEN ||
        (t0_wr_loc - d1) >= CSD_T0_RING_LEN) {
        csd_eq_t0_stage_r = r;
        return l;
    }

    unsigned wslot = t0_wr_loc & CSD_T0_RING_MASK;
    t0_rin[wslot][0] = (int)l;
    t0_rin[wslot][1] = (int)r;
    t0_wr_loc++;
    t0_wr_pub = t0_wr_loc;

    /* Keep 4 frames of pipeline slack so USB microframe bursts on tile[0]
     * (3 HP cores) cannot underrun the normal-priority EQ workers at 384 kHz. */
    if ((t0_wr_loc - t0_ord_loc) > 4u &&
        t0_ord_loc != d0 && t0_ord_loc != d1) {
        unsigned rslot = t0_ord_loc & CSD_T0_RING_MASK;
        unsigned ol = (unsigned)t0_rout[rslot][0];
        csd_eq_t0_stage_r = (unsigned)t0_rout[rslot][1];
        t0_ord_loc++;
        return ol;
    }

    /* Pipeline fill (first frame after engage): pass through. */
    csd_eq_t0_stage_r = r;
    return l;
}

static volatile unsigned t0_cur_hz     = 0u;
static volatile unsigned t0_pending_hz = 0u;
static volatile unsigned t0_rate_dirty = 0u;
unsigned csd_eq_t0_watch = 0u;

void csd_eq_t0_set_rate(unsigned hz)
{
    if (hz == 0u || hz == t0_cur_hz) return;
    /* DoP carriers are the 44.1 kHz high-rate family only: DoP64 needs
     * >= 176.4 kHz and DoP128 needs >= 352.8 kHz. 48 kHz-family rates
     * (192/384 kHz), 96 kHz and lower never carry standard DoP, so keep the
     * worker fast path free of DoP work there. */
    csd_eq_t0_watch = (hz == 176400u || hz == 352800u) ? 1u : 0u;
    /* Do NOT wipe the kernel here: notify AudioHwRemoteTile0 to reload the
     * persisted kernel for the new sample rate from QSPI flash. */
    t0_cur_hz = hz;
    t0_pending_hz = hz;
    t0_rate_dirty = 1u;
}

unsigned csd_eq_t0_poll_rate_change(void)
{
    if (!t0_rate_dirty) return 0u;
    t0_rate_dirty = 0u;
    return t0_pending_hz;
}

static inline volatile int32_t *t0_k_bank(unsigned sel)
{
    return sel ? t0_k_word_b : t0_k_word;
}

static inline unsigned t0_k_fill_sel(void)
{
    if (t0_k_ws == t0_k_pub) t0_k_ws ^= 1u;
    return t0_k_ws;
}

/* Publish the bank currently being filled, then switch the fill bank. Always
 * called on the single control writer; workers snapshot t0_k_pub after they
 * observe the new sequence number. */
static void t0_k_publish(unsigned taps, unsigned en)
{
    t0_k_taps = taps;
    t0_k_en = en;
    t0_k_pub = t0_k_ws;
    t0_k_ws ^= 1u;
    __asm__ __volatile__("" ::: "memory");
    t0_k_seq++;
}

void csd_eq_t0_reload_from_flash(unsigned hz)
{
    unsigned taps = 0u;
    volatile int32_t *dst = t0_k_bank(t0_k_fill_sel());
    if (csd_eq_flash_load(hz, &taps, (int *)dst, CSD_KERNEL_MAX_TAPS)) {
        t0_eq_vol_off_db8 = csd_eq_flash_get_vol_off_db8();
        csd_eq_t0_coef_commit(taps);
    }
}

void csd_eq_t0_persist_cur(void)
{
    unsigned hz = t0_cur_hz;
    if (hz == 0u) hz = 48000u;
    unsigned taps = t0_k_taps;
    volatile int32_t *src = t0_k_bank(t0_k_pub);
    if (t0_k_en && taps > 0u && taps <= CSD_KERNEL_MAX_TAPS) {
        csd_eq_flash_set_vol_off_db8(t0_eq_vol_off_db8);
        csd_eq_flash_save(hz, taps, (const int *)src);
    }
}

void csd_eq_t0_erase_cur(void)
{
    csd_eq_flash_erase(0u);
}

void csd_eq_t0_save_rate(unsigned hz, unsigned taps)
{
    if (taps == 0u || taps > CSD_KERNEL_MAX_TAPS) return;
    csd_eq_flash_set_vol_off_db8(t0_eq_vol_off_db8);
    volatile int32_t *src = t0_k_bank(t0_k_ws);
    csd_eq_flash_save(hz, taps, (const int *)src);
    unsigned cur = t0_cur_hz ? t0_cur_hz : 48000u;
    if (hz == cur) {
        csd_eq_t0_coef_commit(taps);
    } else if (t0_k_ws == t0_k_pub) {
        /* Do not fill the live bank for a non-current rate. */
        t0_k_ws ^= 1u;
    }
}

void csd_eq_t0_set_dsd(unsigned dsd)
{
    t0_dsd = dsd ? 1u : 0u;
}

void csd_eq_t0_coef_write(unsigned idx, int val)
{
    if (idx < CSD_KERNEL_MAX_TAPS) {
        volatile int32_t *dst = t0_k_bank(t0_k_fill_sel());
        dst[idx] = (int32_t)val;
    }
}

void csd_eq_t0_coef_commit(unsigned taps)
{
    if (taps == 0u || taps > CSD_KERNEL_MAX_TAPS) return;
    t0_k_publish(taps, 1u);
}

void csd_eq_t0_coef_restore(void)
{
    t0_k_bank(t0_k_ws)[0] = 0x40000000;
    t0_eq_vol_off_db8 = 0;
    t0_k_publish(1u, 0u);
}

void csd_eq_t0_set_en(unsigned en)
{
    t0_eq_en = en ? 1u : 0u;
    if (!t0_eq_en) {
        t0_k_bank(t0_k_ws)[0] = 0x40000000;
        t0_k_publish(1u, 0u);
    } else if (!t0_k_en) {
        unsigned hz = t0_cur_hz ? t0_cur_hz : 48000u;
        csd_eq_t0_reload_from_flash(hz);
    } else {
        t0_k_seq++;
    }
}

unsigned csd_eq_t0_get_en(void) { return t0_eq_en; }
void csd_eq_t0_set_vol_off_db8(int db8) { t0_eq_vol_off_db8 = db8; }
int  csd_eq_t0_get_vol_off_db8(void) { return (t0_eq_en && t0_k_en) ? t0_eq_vol_off_db8 : 0; }
unsigned csd_eq_t0_is_engaged(void) { return t0_engaged; }

void csd_eq_t0_poll_config(unsigned ch)
{
    unsigned seq = t0_k_seq;
    if (seq == t0_applied_seq[ch]) return;
    t0_applied_seq[ch] = seq;

    /* Pause producer immediately so t0_wr_pub freezes during adoption. */
    t0_engaged = 0u;
    t0_ready[ch] = 0;

    unsigned en = t0_k_en && t0_eq_en;
    unsigned taps = t0_k_taps;
    t0_live_taps[ch] = 0u;
    if (en && taps > 0u && taps <= CSD_KERNEL_MAX_TAPS) {
        volatile int32_t *src = t0_k_bank(t0_k_pub);
        for (unsigned i = 0u; i < taps; i++) {
            t0_k_live[ch][i] = src[i];
        }
        memset(t0_fir_hist[ch], 0, sizeof t0_fir_hist[ch]);
        filter_fir_s32_init(&t0_fir_vpu[ch], t0_fir_hist[ch], taps, t0_k_live[ch], 0);
        t0_live_taps[ch] = taps;
        t0_ready[ch] = 1;
    }

    /* Barrier: ch 1 signals done and waits for ch 0 to commit cursors. */
    t0_cfg_done[ch] = seq;
    if (ch == 0u) {
        while (t0_cfg_done[1] != seq && t0_k_seq == seq) { }
        if (t0_k_seq != seq) return;
        unsigned w = t0_wr_pub;
        t0_rd[0] = w;
        t0_rd[1] = w;
        t0_done[0] = w;
        t0_done[1] = w;
        t0_gen = seq;
        t0_engaged = (t0_ready[0] && t0_ready[1]) ? 1u : 0u;
    } else {
        while (t0_gen != seq && t0_k_seq == seq) { }
    }
}

unsigned csd_eq_t0_step_dop(unsigned ch)
{
    if (!t0_engaged) return 0u;
    unsigned rd = t0_rd[ch];
    if (rd == t0_wr_pub) return 0u;
    unsigned slot = rd & CSD_T0_RING_MASK;
    int32_t x = (int32_t)t0_rin[slot][ch];

    t0_dop_state_t *d = &t0_dop_st[ch];
    unsigned m = t0_dop_marker((unsigned)x);
    if (m != 0u &&
        t0_dop_marker((unsigned)t0_rin[slot][ch ^ 1u]) != m) {
        m = 0u;
    }
    if (m == 0u) {
        if (d->bypass) {
            d->cnt = 0u;
            d->expect = 0u;
            if (++d->leave >= 8u) {
                d->bypass = 0u;
                d->leave = 0u;
                t0_dop_restart(ch);
            }
        } else if (d->cnt != 0u) {
            d->cnt = 0u;
            d->expect = 0u;
        }
    } else if (d->bypass) {
        if (d->expect == 0u || m == d->expect) {
            d->expect = m ^ 0xFFu;
            d->leave = 0u;
        } else {
            d->expect = 0u;
            if (++d->leave >= 8u) {
                d->bypass = 0u;
                d->leave = 0u;
                d->cnt = 0u;
                t0_dop_restart(ch);
            }
        }
    } else {
        if (d->expect == 0u || m == d->expect) {
            d->expect = m ^ 0xFFu;
            if (++d->cnt >= 4u) d->bypass = 1u;
        } else {
            d->cnt = 1u;
            d->expect = m ^ 0xFFu;
        }
    }

    if (!d->bypass && t0_ready[ch]) {
        x = filter_fir_s32(&t0_fir_vpu[ch], x);
    }
    t0_rout[slot][ch] = (int)x;
    rd++;
    t0_rd[ch] = rd;
    t0_done[ch] = rd;
    return 1u;
}

/* Fast path used at every rate where DoP cannot occur: identical to the
 * pre-DoP worker body (zero extra work at 96 kHz/4096 taps and 384 kHz). */
unsigned csd_eq_t0_run(unsigned ch, unsigned watch)
{
    if (t0_k_seq != t0_applied_seq[ch]) csd_eq_t0_poll_config(ch);
    if (!watch) {
        if (!t0_engaged) return 0u;
        unsigned rd = t0_rd[ch];
        if (rd == t0_wr_pub) return 0u;
        unsigned slot = rd & CSD_T0_RING_MASK;
        int32_t x = (int32_t)t0_rin[slot][ch];
        if (t0_ready[ch]) {
            x = filter_fir_s32(&t0_fir_vpu[ch], x);
        }
        t0_rout[slot][ch] = (int)x;
        rd++;
        t0_rd[ch] = rd;
        t0_done[ch] = rd;
        return 1u;
    }
    return csd_eq_t0_step_dop(ch);
}

unsigned csd_eq_t0_step(unsigned ch)
{
    if (!t0_engaged) return 0u;
    unsigned rd = t0_rd[ch];
    if (rd == t0_wr_pub) return 0u;
    unsigned slot = rd & CSD_T0_RING_MASK;
    int32_t x = (int32_t)t0_rin[slot][ch];
    if (t0_ready[ch]) {
        x = filter_fir_s32(&t0_fir_vpu[ch], x);
    }
    t0_rout[slot][ch] = (int)x;
    rd++;
    t0_rd[ch] = rd;
    t0_done[ch] = rd;
    return 1u;
}
